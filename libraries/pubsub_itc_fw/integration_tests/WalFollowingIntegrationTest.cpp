// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file WalFollowingIntegrationTest.cpp
 * @brief Followers catch up on a WAL that is being written fast, through the reading thread, and are
 *        handed over to new records without a gap or a repeat.
 *
 * One reactor holds the thread that owns the WAL, which writes records on a recurring timer and sends
 * each handed-over follower its new records itself, and the reading thread. A second reactor holds the
 * followers, which connect once many records are already written, so that they catch up while writing
 * goes on. Each record is a WalAck carrying its own number. Each follower checks, independently of the
 * client, that it accepts every record exactly once and in order. The design is
 * docs/availability/following_the_wal.md.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <pubsub_itc_fw/Wal.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalFollowerClient.hpp>
#include <pubsub_itc_fw/WalFollowerService.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/WalReadingThread.hpp>

#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

#include <replication_messages.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;
using pubsub_itc_fw::tests_common::make_allocator_config;
using pubsub_itc_fw::tests_common::make_queue_config;

namespace pubsub_itc_fw {

namespace {

constexpr ThreadID owner_thread_id{1};
constexpr ThreadID reading_thread_id{2};
constexpr size_t segment_size = 1U << 20U; // small, so that reading crosses segments as they are made

// The record a follower is sent: a WalAck carrying the record's own number.
void encode_record(int64_t seq_no, std::vector<uint8_t>& out) {
    WalAck record{};
    record.seq_no = seq_no;
    out.resize(fixed_encoded_size(record));
    size_t written = 0;
    size_t needed = 0;
    if (!encode(record, out.data(), out.size(), written, needed)) {
        out.clear();
    }
}

WalRecordConverter record_converter() {
    return [](int64_t seq_no, const WalEntryContents& /*entry*/, std::vector<uint8_t>& out) -> ConvertedRecord {
        encode_record(seq_no, out);
        return ConvertedRecord::send(WalAck::message_pdu_id);
    };
}

// Owns the WAL: writes records_per_tick records on each tick, publishes the positions, and sends each
// new record once, as it passes a limit, to every follower handed over at that moment -- as the thread
// that owns a real WAL does, sending what it releases from memory. A follower that was handed over too
// early, or too late, therefore misses records or is sent them twice. A follower named "written" is
// served up to the last written record, any other up to the last committed, which lags commit_lag
// records behind until writing stops.
class OwnerThread : public ApplicationThread, public WalFollowerLinksInterface, public WalFollowerEventsInterface {
  public:
    std::atomic<int64_t> written{0};
    std::atomic<bool> writing{true};
    std::atomic<int> falling_behind_count{0};
    std::atomic<int64_t> committed{0};
    std::atomic<bool> stopped_writing{false}; // set once writing has stopped, after which written does not change
    // When true, a follower's request is answered with the application's value read from the WAL by the reading thread.
    std::atomic<bool> value_from_wal{false};

    OwnerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, std::string directory, WalFollowingPositions& positions, int64_t initial_records,
                int records_per_tick, int64_t commit_lag)
        : ApplicationThread(token, logger, reactor, "OwnerThread", owner_thread_id, make_queue_config(), make_allocator_config("OwnerPool"),
                            ApplicationThreadConfiguration{})
        , directory_(std::move(directory))
        , positions_(positions)
        , initial_records_(initial_records)
        , records_per_tick_(records_per_tick)
        , commit_lag_(commit_lag) {}

    // WalFollowerLinksInterface
    void send_to_reading_thread(std::unique_ptr<WalReadingCommand> command) override {
        post_message(reading_thread_id, carry(get_thread_id(), std::move(command)));
    }
    void send_declined(const ConnectionID& to, const WalFollowDeclined& declined) override {
        send_pdu(to, WalFollowDeclined::message_pdu_id, 0, declined);
    }
    void send_caught_up(const ConnectionID& to, const WalFollowCaughtUp& caught_up) override {
        send_pdu(to, WalFollowCaughtUp::message_pdu_id, 0, caught_up);
    }
    void send_leader_changed(const ConnectionID& to, const WalLeaderChanged& changed) override {
        send_pdu(to, WalLeaderChanged::message_pdu_id, 0, changed);
    }

    // WalFollowerEventsInterface
    void follower_handed_over(const ConnectionID& follower, int64_t /*through*/, int64_t /*records_sent*/, WalPosition /*resume_at*/) override {
        // From the next record released after now: the follower holds everything up to the limit now.
        handed_over_[follower.get_value()] = limits_[follower.get_value()];
    }
    void follower_progress(const ConnectionID& /*follower*/, int64_t /*sent_through*/) override {}
    void hand_over_falling_behind(const ConnectionID& /*follower*/) override {
        // As the sequencer pauses reading new orders: write nothing for one tick.
        falling_behind_count.fetch_add(1, std::memory_order_acq_rel);
        skip_next_tick_ = true;
    }
    void follower_cannot_be_served(const ConnectionID& /*follower*/, int64_t /*damaged_seq_no*/) override {}
    void declined_while_not_leading(const ConnectionID& /*follower*/) override {}
    void reading_stopped() override {}

  protected:
    void on_initial_event() override {
        wal_.open(directory_, segment_size);
        write(initial_records_);
        service_ = std::make_unique<WalFollowerService>(get_logger(), wal_, positions_, *this, *this);
        start_timer(create_timer(TimerType(TimerType::Recurring)), std::chrono::microseconds{100});
    }

    void on_timer_event(TimerID /*id*/) override {
        if (writing.load(std::memory_order_acquire)) {
            if (skip_next_tick_) {
                skip_next_tick_ = false;
            } else {
                write(records_per_tick_);
            }
        } else {
            publish_committed(last_seq_no_); // nothing more lags once writing stops
            stopped_writing.store(true, std::memory_order_release);
        }
        send_new_records();
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        if (message.pdu_id() != WalFollowRequest::message_pdu_id) {
            return;
        }
        BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().capacity());
        size_t consumed = 0;
        size_t arena_needed = 0;
        WalFollowRequestView request{};
        if (!decode(request, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
            return;
        }
        const FollowerLimit limit = request.follower_name == "written" ? FollowerLimit::LastWritten : FollowerLimit::LastCommitted;
        limits_[message.connection_id().get_value()] = limit;
        handed_over_.erase(message.connection_id().get_value());
        if (value_from_wal.load(std::memory_order_acquire)) {
            WalFollowStart start{};
            start.message.request_number = request.request_number;
            start.message.after_seq_no = request.last_seq_no;
            start.message.serving_through_seq_no = positions_.limit(limit);
            start.application_value_from_wal = true;
            service_->serve(message.connection_id(), request.last_seq_no, limit, 0, CaughtUpMessage::Send, start);
            return;
        }
        service_->on_follow_request(message.connection_id(), request, Leading::Leads, limit, 0, 0);
    }

    void on_itc_message(const EventMessage& message) override {
        // The race the hand-over's comparison exists for, made certain rather than left to timing:
        // before each of the first reports reaches the service, more records are released, as orders
        // keep arriving while the reading thread reports, so that the report falls short.
        if (carries_report(message) && reports_made_short_ < reports_to_make_short && writing.load(std::memory_order_acquire)) {
            ++reports_made_short_;
            write(records_per_tick_);
            send_new_records();
        }
        static_cast<void>(service_->on_inter_thread_message(message));
    }

    void on_connection_lost(const ConnectionID& id, const std::string& /*reason*/) override {
        service_->on_connection_lost(id);
        handed_over_.erase(id.get_value());
    }

  private:
    // Enough that every follower of the test has its first report fall short at least once.
    static constexpr int reports_to_make_short = 4;

    static bool carries_report(const EventMessage& message) {
        if (message.payload() == nullptr || message.payload_size() != static_cast<int>(sizeof(WalReadingReport))) {
            return false;
        }
        uint32_t identity = 0;
        std::memcpy(&identity, message.payload(), sizeof(identity));
        return identity == WalReadingReport::marker;
    }

    void write(int64_t count) {
        const uint8_t byte = 0;
        for (int64_t i = 0; i < count; ++i) {
            ++last_seq_no_;
            wal_.append(last_seq_no_, 1, &byte, 1, 0, 1);
            positions_.publish_written(last_seq_no_, wal_.write_position());
        }
        publish_committed(last_seq_no_ > commit_lag_ ? last_seq_no_ - commit_lag_ : 0);
        written.store(last_seq_no_, std::memory_order_release);
    }

    void publish_committed(int64_t seq_no) {
        committed.store(seq_no, std::memory_order_release);
        positions_.publish_committed(seq_no);
    }

    // Each record that has passed a limit since the last tick is sent, once, to every follower of that
    // limit handed over now.
    void send_new_records() {
        for (const FollowerLimit kind : {FollowerLimit::LastWritten, FollowerLimit::LastCommitted}) {
            int64_t& sent_through = released_through_[static_cast<int>(kind)];
            const int64_t limit = positions_.limit(kind);
            while (sent_through < limit) {
                ++sent_through;
                encode_record(sent_through, encoded_);
                for (const auto& [value, follower_kind] : handed_over_) {
                    if (follower_kind == kind) {
                        send_pdu_payload(ConnectionID{value}, WalAck::message_pdu_id, sent_through, encoded_.data(), encoded_.size());
                    }
                }
            }
        }
    }

    std::string directory_;
    WalFollowingPositions& positions_;
    int64_t initial_records_;
    int records_per_tick_;
    int64_t commit_lag_;
    Wal wal_;
    int64_t last_seq_no_{0};
    bool skip_next_tick_{false};
    int reports_made_short_{0};
    std::unique_ptr<WalFollowerService> service_;
    std::unordered_map<int, FollowerLimit> limits_;
    std::unordered_map<int, FollowerLimit> handed_over_;
    int64_t released_through_[3]{0, 0, 0}; // for each FollowerLimit, the last record sent to its handed-over followers
    std::vector<uint8_t> encoded_;
};

// Follows the WAL through WalFollowerClient, and checks for itself that every record it accepts is the
// one after the last.
class FollowerThread : public ApplicationThread, public WalFollowerClientLinksInterface {
  public:
    std::atomic<int64_t> last_accepted{0};
    std::atomic<int64_t> accepted{0};
    std::atomic<int64_t> out_of_order{0};
    std::atomic<int64_t> gaps{0};
    std::atomic<int64_t> count_mismatches{0};
    std::atomic<int64_t> times_caught_up{0};
    std::atomic<int64_t> first_catch_up_records_sent{-1};
    std::atomic<int64_t> above_limit{0};
    // The application's value on the WalFollowStarted that started the latest answer, or -1 before one arrives.
    std::atomic<int64_t> started_application_value{-1};

    // @p limit is the owner's committed position, which this follower must never be sent past, or null
    // for a follower served up to the last written record. @p start is the last record it holds already.
    FollowerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, ThreadID id, const std::string& name, const std::atomic<int64_t>* limit,
                   int64_t start = 0)
        : ApplicationThread(token, logger, reactor, "Follower-" + name, id, make_queue_config(), make_allocator_config("FollowerPool-" + name),
                            ApplicationThreadConfiguration{})
        , last_accepted(start)
        , client_(name, true, start, *this)
        , limit_(limit) {}

    void send_follow_request(const ConnectionID& to, const WalFollowRequest& request) override {
        send_pdu(to, WalFollowRequest::message_pdu_id, 0, request);
    }

  protected:
    void on_initial_event() override {
        connect_to_service("owner");
    }

    void on_connection_established(ConnectionID id) override {
        client_.on_connected(id);
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().capacity());
        size_t consumed = 0;
        size_t arena_needed = 0;
        const auto size = static_cast<size_t>(message.payload_size());
        if (message.pdu_id() == WalAck::message_pdu_id) {
            WalAckView record{};
            if (!decode(record, message.payload(), size, consumed, arena, arena_needed) || record.seq_no != message.seq_no()) {
                out_of_order.fetch_add(1, std::memory_order_acq_rel);
                return;
            }
            // The committed position only rises, so a record above it as read now was above it when sent.
            if (limit_ != nullptr && record.seq_no > limit_->load(std::memory_order_acquire)) {
                above_limit.fetch_add(1, std::memory_order_acq_rel);
            }
            switch (client_.on_record(message.connection_id(), record.seq_no)) {
                case WalFollowerClient::RecordVerdict::Accept:
                    if (record.seq_no != last_accepted.load(std::memory_order_relaxed) + 1) {
                        out_of_order.fetch_add(1, std::memory_order_acq_rel);
                    }
                    last_accepted.store(record.seq_no, std::memory_order_release);
                    accepted.fetch_add(1, std::memory_order_acq_rel);
                    return;
                case WalFollowerClient::RecordVerdict::AlreadyHeld:
                    return;
                case WalFollowerClient::RecordVerdict::Gap:
                    gaps.fetch_add(1, std::memory_order_acq_rel);
                    return;
                case WalFollowerClient::RecordVerdict::ForAnEarlierRequest:
                    return;
            }
        }
        if (message.pdu_id() == WalFollowStarted::message_pdu_id) {
            WalFollowStartedView started{};
            if (decode(started, message.payload(), size, consumed, arena, arena_needed)) {
                client_.on_started(message.connection_id(), started);
                started_application_value.store(started.application_value, std::memory_order_release);
            }
            return;
        }
        if (message.pdu_id() == WalFollowCaughtUp::message_pdu_id) {
            WalFollowCaughtUpView caught_up{};
            if (!decode(caught_up, message.payload(), size, consumed, arena, arena_needed)) {
                return;
            }
            if (client_.on_caught_up(message.connection_id(), caught_up) == WalFollowerClient::CaughtUpVerdict::CaughtUp) {
                if (times_caught_up.fetch_add(1, std::memory_order_acq_rel) == 0) {
                    first_catch_up_records_sent.store(caught_up.records_sent, std::memory_order_release);
                }
            } else {
                count_mismatches.fetch_add(1, std::memory_order_acq_rel);
            }
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    WalFollowerClient client_;
    const std::atomic<int64_t>* limit_;
};

// Writes 100 records but publishes a write position covering only the first 50, while publishing a limit
// of 100: as if the other 50 were still being written. The reading thread must send 50 and no more. Then,
// when told, it publishes the rest, and the follower must be sent them too.
class PartlyPublishedOwnerThread : public ApplicationThread, public WalFollowerLinksInterface, public WalFollowerEventsInterface {
  public:
    static constexpr int64_t records = 100;
    static constexpr int64_t published = 50;
    std::atomic<bool> ready{false};
    std::atomic<bool> publish_the_rest{false};

    PartlyPublishedOwnerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, std::string directory, WalFollowingPositions& positions)
        : ApplicationThread(token, logger, reactor, "OwnerThread", owner_thread_id, make_queue_config(), make_allocator_config("OwnerPool"),
                            ApplicationThreadConfiguration{})
        , directory_(std::move(directory))
        , positions_(positions) {}

    void send_to_reading_thread(std::unique_ptr<WalReadingCommand> command) override {
        post_message(reading_thread_id, carry(get_thread_id(), std::move(command)));
    }
    void send_declined(const ConnectionID& /*to*/, const WalFollowDeclined& /*declined*/) override {}
    void send_caught_up(const ConnectionID& to, const WalFollowCaughtUp& caught_up) override {
        send_pdu(to, WalFollowCaughtUp::message_pdu_id, 0, caught_up);
    }
    void send_leader_changed(const ConnectionID& /*to*/, const WalLeaderChanged& /*changed*/) override {}
    void follower_handed_over(const ConnectionID& /*follower*/, int64_t /*through*/, int64_t /*records_sent*/, WalPosition /*resume_at*/) override {}
    void hand_over_falling_behind(const ConnectionID& /*follower*/) override {}
    void follower_progress(const ConnectionID& /*follower*/, int64_t /*sent_through*/) override {}
    void follower_cannot_be_served(const ConnectionID& /*follower*/, int64_t /*damaged_seq_no*/) override {}
    void declined_while_not_leading(const ConnectionID& /*follower*/) override {}
    void reading_stopped() override {}

  protected:
    void on_initial_event() override {
        wal_.open(directory_, segment_size);
        const uint8_t byte = 0;
        for (int64_t seq_no = 1; seq_no <= records; ++seq_no) {
            wal_.append(seq_no, 1, &byte, 1, 0, 1);
            if (seq_no == published) {
                positions_.publish_written(seq_no, wal_.write_position());
            }
        }
        end_ = wal_.write_position();
        positions_.publish_committed(records); // the limit, deliberately ahead of the published write position
        service_ = std::make_unique<WalFollowerService>(get_logger(), wal_, positions_, *this, *this);
        start_timer(create_timer(TimerType(TimerType::Recurring)), std::chrono::microseconds{1000});
        ready.store(true, std::memory_order_release);
    }

    void on_timer_event(TimerID /*id*/) override {
        if (publish_the_rest.load(std::memory_order_acquire) && !published_the_rest_) {
            published_the_rest_ = true;
            positions_.publish_written(records, end_);
            // Asked again, the reading thread reads on from where it stopped.
            WalFollowRequestView request{};
            request.follower_name = "follower";
            request.last_seq_no = published;
            request.wants_new_records = false;
            // The number of the follower's own request, so that its client takes this answer as the answer to it.
            request.request_number = follower_request_number_;
            service_->on_follow_request(follower_, request, Leading::Leads, FollowerLimit::LastCommitted, 0, 0);
        }
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        if (message.pdu_id() != WalFollowRequest::message_pdu_id) {
            return;
        }
        BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().capacity());
        size_t consumed = 0;
        size_t arena_needed = 0;
        WalFollowRequestView request{};
        if (!decode(request, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
            return;
        }
        follower_ = message.connection_id();
        follower_request_number_ = request.request_number;
        service_->on_follow_request(message.connection_id(), request, Leading::Leads, FollowerLimit::LastCommitted, 0, 0);
    }

    void on_itc_message(const EventMessage& message) override {
        static_cast<void>(service_->on_inter_thread_message(message));
    }

  private:
    std::string directory_;
    WalFollowingPositions& positions_;
    Wal wal_;
    WalPosition end_{};
    bool published_the_rest_{false};
    ConnectionID follower_;
    int64_t follower_request_number_{0};
    std::unique_ptr<WalFollowerService> service_;
};

// Writes 100 records and publishes them all; its reading thread finds record 60 damaged
// (damaging_converter). A follower asking from before it must be sent the records before it and never
// told it caught up; one asking from 60 or later must be served and handed over as usual.
class DamagedRecordOwnerThread : public ApplicationThread, public WalFollowerLinksInterface, public WalFollowerEventsInterface {
  public:
    static constexpr int64_t records = 100;
    static constexpr int64_t damaged_record = 60;
    std::atomic<bool> ready{false};
    std::atomic<int64_t> cannot_be_served_count{0};
    std::atomic<int64_t> damaged_seq_no_reported{0};
    std::atomic<int64_t> handed_over_count{0};

    DamagedRecordOwnerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, std::string directory, WalFollowingPositions& positions)
        : ApplicationThread(token, logger, reactor, "OwnerThread", owner_thread_id, make_queue_config(), make_allocator_config("OwnerPool"),
                            ApplicationThreadConfiguration{})
        , directory_(std::move(directory))
        , positions_(positions) {}

    void send_to_reading_thread(std::unique_ptr<WalReadingCommand> command) override {
        post_message(reading_thread_id, carry(get_thread_id(), std::move(command)));
    }
    void send_declined(const ConnectionID& /*to*/, const WalFollowDeclined& /*declined*/) override {}
    void send_caught_up(const ConnectionID& to, const WalFollowCaughtUp& caught_up) override {
        send_pdu(to, WalFollowCaughtUp::message_pdu_id, 0, caught_up);
    }
    void send_leader_changed(const ConnectionID& /*to*/, const WalLeaderChanged& /*changed*/) override {}
    void follower_handed_over(const ConnectionID& /*follower*/, int64_t /*through*/, int64_t /*records_sent*/, WalPosition /*resume_at*/) override {
        handed_over_count.fetch_add(1, std::memory_order_acq_rel);
    }
    void hand_over_falling_behind(const ConnectionID& /*follower*/) override {}
    void follower_progress(const ConnectionID& /*follower*/, int64_t /*sent_through*/) override {}
    void follower_cannot_be_served(const ConnectionID& /*follower*/, int64_t damaged_seq_no) override {
        damaged_seq_no_reported.store(damaged_seq_no, std::memory_order_release);
        cannot_be_served_count.fetch_add(1, std::memory_order_acq_rel);
    }
    void declined_while_not_leading(const ConnectionID& /*follower*/) override {}
    void reading_stopped() override {}

  protected:
    void on_initial_event() override {
        wal_.open(directory_, segment_size);
        const uint8_t byte = 0;
        for (int64_t seq_no = 1; seq_no <= records; ++seq_no) {
            wal_.append(seq_no, 1, &byte, 1, 0, 1);
        }
        positions_.publish_written(records, wal_.write_position());
        positions_.publish_committed(records);
        service_ = std::make_unique<WalFollowerService>(get_logger(), wal_, positions_, *this, *this);
        ready.store(true, std::memory_order_release);
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        if (message.pdu_id() != WalFollowRequest::message_pdu_id) {
            return;
        }
        BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().capacity());
        size_t consumed = 0;
        size_t arena_needed = 0;
        WalFollowRequestView request{};
        if (!decode(request, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
            return;
        }
        service_->on_follow_request(message.connection_id(), request, Leading::Leads, FollowerLimit::LastCommitted, 0, 0);
    }

    void on_itc_message(const EventMessage& message) override {
        static_cast<void>(service_->on_inter_thread_message(message));
    }

  private:
    std::string directory_;
    WalFollowingPositions& positions_;
    Wal wal_;
    std::unique_ptr<WalFollowerService> service_;
};

// As record_converter, but finds DamagedRecordOwnerThread::damaged_record damaged.
WalRecordConverter damaging_converter() {
    return [](int64_t seq_no, const WalEntryContents& entry, std::vector<uint8_t>& out) -> ConvertedRecord {
        if (seq_no == DamagedRecordOwnerThread::damaged_record) {
            return ConvertedRecord::damaged();
        }
        return record_converter()(seq_no, entry, out);
    };
}

bool wait_for(const std::function<bool()>& condition, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

ReactorConfiguration reactor_configuration() {
    ReactorConfiguration configuration{};
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
    configuration.init_phase_timeout_ = std::chrono::milliseconds(10'000);
    configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
    configuration.connect_timeout = std::chrono::milliseconds(2000);
    return configuration;
}

} // un-named namespace

TEST(WalFollowingIntegrationTest, FollowersCatchUpWhileTheWalIsWrittenAndAreHandedOverWithoutAGapOrARepeat) {
#ifdef USING_VALGRIND
    constexpr int64_t initial_records = 5000;
    constexpr int64_t write_until = 20'000;
    const std::chrono::milliseconds timeout{120'000};
#else
    constexpr int64_t initial_records = 20'000;
    constexpr int64_t write_until = 80'000;
    const std::chrono::milliseconds timeout{30'000};
#endif
    constexpr int records_per_tick = 5;
    constexpr int64_t commit_lag = 25;

    LoggerWithSink logger(FwLogLevel::Info);
    const std::string directory = tests_common::make_scratch_directory("wal_following");
    WalFollowingPositions positions;

    const ServiceRegistry owner_registry;
    auto owner_reactor = std::make_unique<Reactor>(reactor_configuration(), owner_registry, logger.logger);
    owner_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, owner_thread_id);
    auto owner = ApplicationThread::create<OwnerThread>(logger.logger, *owner_reactor, directory, positions, initial_records, records_per_tick, commit_lag);
    auto reading = ApplicationThread::create<WalReadingThread>(logger.logger, *owner_reactor, "WalReadingThread", reading_thread_id, make_queue_config(),
                                                               make_allocator_config("ReadingPool"), owner_thread_id, directory, positions,
                                                               std::vector<WalRecordConverter>{record_converter()}, WalApplicationValueReader{});
    owner_reactor->register_thread(owner);
    owner_reactor->register_thread(reading);
    ThreadWithJoinTimeout owner_reactor_thread([&]() { owner_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return owner_reactor->is_initialized(); }, timeout));
    ASSERT_TRUE(wait_for([&]() { return owner->written.load(std::memory_order_acquire) >= initial_records; }, timeout));
    const uint16_t port = owner_reactor->get_inbound_listener_port(0);

    ServiceRegistry follower_registry;
    follower_registry.add("owner", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});
    auto follower_reactor = std::make_unique<Reactor>(reactor_configuration(), follower_registry, logger.logger);
    auto served_written = ApplicationThread::create<FollowerThread>(logger.logger, *follower_reactor, ThreadID{1}, "written", nullptr);
    auto served_committed = ApplicationThread::create<FollowerThread>(logger.logger, *follower_reactor, ThreadID{2}, "committed", &owner->committed);
    follower_reactor->register_thread(served_written);
    follower_reactor->register_thread(served_committed);
    ThreadWithJoinTimeout follower_reactor_thread([&]() { follower_reactor->run(); });

    // Both catch up while writing goes on, and go on receiving new records once handed over.
    ASSERT_TRUE(wait_for([&]() { return owner->written.load(std::memory_order_acquire) >= write_until; }, timeout));
    owner->writing.store(false, std::memory_order_release);
    ASSERT_TRUE(wait_for([&]() { return owner->stopped_writing.load(std::memory_order_acquire); }, timeout));
    const int64_t final_seq_no = owner->written.load(std::memory_order_acquire);
    for (const auto& follower : {served_written, served_committed}) {
        EXPECT_TRUE(wait_for([&]() { return follower->last_accepted.load(std::memory_order_acquire) == final_seq_no; }, timeout))
            << "a follower reached " << follower->last_accepted.load() << " of " << final_seq_no;
        EXPECT_EQ(follower->accepted.load(), final_seq_no) << "every record accepted exactly once";
        EXPECT_EQ(follower->out_of_order.load(), 0);
        EXPECT_EQ(follower->gaps.load(), 0);
        EXPECT_EQ(follower->count_mismatches.load(), 0);
        EXPECT_EQ(follower->above_limit.load(), 0) << "a follower was sent a record above its limit";
        EXPECT_GE(follower->times_caught_up.load(), 1);
        // The catch-up came from the reading thread, and was a real one.
        EXPECT_GE(follower->first_catch_up_records_sent.load(), initial_records);
    }

    follower_reactor->shutdown("test complete");
    owner_reactor->shutdown("test complete");
    if (follower_reactor_thread.joinable()) {
        follower_reactor_thread.join();
    }
    if (owner_reactor_thread.joinable()) {
        owner_reactor_thread.join();
    }
    tests_common::remove_scratch_directory(directory);
}

// The reading thread reads only before the write position the owning thread has published, so that it
// reads only records completely written, even when the follower's limit is further on.
TEST(WalFollowingIntegrationTest, TheReadingThreadNeverReadsPastThePublishedWritePosition) {
    const std::chrono::milliseconds timeout{30'000};
    LoggerWithSink logger(FwLogLevel::Info);
    const std::string directory = tests_common::make_scratch_directory("wal_following_partly_published");
    WalFollowingPositions positions;

    const ServiceRegistry owner_registry;
    auto owner_reactor = std::make_unique<Reactor>(reactor_configuration(), owner_registry, logger.logger);
    owner_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, owner_thread_id);
    auto owner = ApplicationThread::create<PartlyPublishedOwnerThread>(logger.logger, *owner_reactor, directory, positions);
    auto reading = ApplicationThread::create<WalReadingThread>(logger.logger, *owner_reactor, "WalReadingThread", reading_thread_id, make_queue_config(),
                                                               make_allocator_config("ReadingPool"), owner_thread_id, directory, positions,
                                                               std::vector<WalRecordConverter>{record_converter()}, WalApplicationValueReader{});
    owner_reactor->register_thread(owner);
    owner_reactor->register_thread(reading);
    ThreadWithJoinTimeout owner_reactor_thread([&]() { owner_reactor->run(); });
    // The reactor sets up its listeners after the threads' initial events, so the port is read only once
    // it says it is initialized.
    ASSERT_TRUE(wait_for([&]() { return owner->ready.load(std::memory_order_acquire) && owner_reactor->is_initialized(); }, timeout));
    const uint16_t port = owner_reactor->get_inbound_listener_port(0);

    ServiceRegistry follower_registry;
    follower_registry.add("owner", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});
    auto follower_reactor = std::make_unique<Reactor>(reactor_configuration(), follower_registry, logger.logger);
    auto follower = ApplicationThread::create<FollowerThread>(logger.logger, *follower_reactor, ThreadID{1}, "follower", nullptr);
    follower_reactor->register_thread(follower);
    ThreadWithJoinTimeout follower_reactor_thread([&]() { follower_reactor->run(); });

    // Sent the records before the published position, and told it has caught up there.
    ASSERT_TRUE(wait_for([&]() { return follower->times_caught_up.load(std::memory_order_acquire) >= 1; }, timeout));
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // time for anything more to arrive, which must not
    EXPECT_EQ(follower->last_accepted.load(), PartlyPublishedOwnerThread::published) << "records past the published write position were read";

    // Once the rest is published, it is sent too.
    owner->publish_the_rest.store(true, std::memory_order_release);
    EXPECT_TRUE(wait_for([&]() { return follower->last_accepted.load(std::memory_order_acquire) == PartlyPublishedOwnerThread::records; }, timeout))
        << "reached " << follower->last_accepted.load();
    EXPECT_EQ(follower->out_of_order.load(), 0);
    EXPECT_EQ(follower->gaps.load(), 0);

    follower_reactor->shutdown("test complete");
    owner_reactor->shutdown("test complete");
    if (follower_reactor_thread.joinable()) {
        follower_reactor_thread.join();
    }
    if (owner_reactor_thread.joinable()) {
        owner_reactor_thread.join();
    }
    tests_common::remove_scratch_directory(directory);
}

// A record the reading thread cannot read may have been one the follower needed, so a follower asking from
// before it is sent the records before it and is never told it caught up, nor handed over; the owning
// thread is told which record it was. A follower asking from that record or later is served as usual.
TEST(WalFollowingIntegrationTest, AFollowerIsNeverHandedOverPastADamagedRecordButOneAlreadyPastItIs) {
    const std::chrono::milliseconds timeout{30'000};
    LoggerWithSink logger(FwLogLevel::Info);
    const std::string directory = tests_common::make_scratch_directory("wal_following_damaged_record");
    WalFollowingPositions positions;

    const ServiceRegistry owner_registry;
    auto owner_reactor = std::make_unique<Reactor>(reactor_configuration(), owner_registry, logger.logger);
    owner_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, owner_thread_id);
    auto owner = ApplicationThread::create<DamagedRecordOwnerThread>(logger.logger, *owner_reactor, directory, positions);
    auto reading = ApplicationThread::create<WalReadingThread>(logger.logger, *owner_reactor, "WalReadingThread", reading_thread_id, make_queue_config(),
                                                               make_allocator_config("ReadingPool"), owner_thread_id, directory, positions,
                                                               std::vector<WalRecordConverter>{damaging_converter()}, WalApplicationValueReader{});
    owner_reactor->register_thread(owner);
    owner_reactor->register_thread(reading);
    ThreadWithJoinTimeout owner_reactor_thread([&]() { owner_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return owner->ready.load(std::memory_order_acquire) && owner_reactor->is_initialized(); }, timeout));
    const uint16_t port = owner_reactor->get_inbound_listener_port(0);

    ServiceRegistry follower_registry;
    follower_registry.add("owner", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});
    auto follower_reactor = std::make_unique<Reactor>(reactor_configuration(), follower_registry, logger.logger);
    auto before = ApplicationThread::create<FollowerThread>(logger.logger, *follower_reactor, ThreadID{1}, "before", nullptr, int64_t{0});
    auto past = ApplicationThread::create<FollowerThread>(logger.logger, *follower_reactor, ThreadID{2}, "past", nullptr,
                                                          int64_t{DamagedRecordOwnerThread::damaged_record});
    follower_reactor->register_thread(before);
    follower_reactor->register_thread(past);
    ThreadWithJoinTimeout follower_reactor_thread([&]() { follower_reactor->run(); });

    // Waits from here on are EXPECTs, not ASSERTs, so that a failure still reaches the shutdown below: an
    // ASSERT would return with both reactors running, and their threads would crash as the test ends.
    // The follower already past the damaged record is served the rest, and handed over.
    EXPECT_TRUE(wait_for([&]() { return past->times_caught_up.load(std::memory_order_acquire) >= 1; }, timeout));
    EXPECT_EQ(past->last_accepted.load(), DamagedRecordOwnerThread::records);
    EXPECT_EQ(past->out_of_order.load(), 0);

    // The follower from before it is sent every record before it, and the owner is told which record could not be read.
    EXPECT_TRUE(wait_for([&]() { return owner->cannot_be_served_count.load(std::memory_order_acquire) >= 1; }, timeout));
    EXPECT_EQ(owner->damaged_seq_no_reported.load(), DamagedRecordOwnerThread::damaged_record);
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // time for anything more to arrive, which must not
    EXPECT_EQ(before->last_accepted.load(), DamagedRecordOwnerThread::damaged_record - 1);
    EXPECT_EQ(before->times_caught_up.load(), 0) << "a follower was told it caught up past a record that could not be read";
    EXPECT_EQ(owner->handed_over_count.load(), 1) << "only the follower already past the damaged record may be handed over";

    follower_reactor->shutdown("test complete");
    owner_reactor->shutdown("test complete");
    if (follower_reactor_thread.joinable()) {
        follower_reactor_thread.join();
    }
    if (owner_reactor_thread.joinable()) {
        owner_reactor_thread.join();
    }
    tests_common::remove_scratch_directory(directory);
}

namespace {

// The reading thread reads the application's value for WalFollowStarted from the newest records of the WAL: the highest
// value of a committed record, never one written and not yet committed, and from an older segment when the newest gives
// none. The reader here gives each seventh record's number, up to a ceiling.
void the_reading_thread_reads_the_application_value(int64_t ceiling, int64_t expected) {
    constexpr int64_t initial_records = 60'000; // more than one segment
    constexpr int64_t commit_lag = 25;
    const std::chrono::milliseconds timeout{30'000};
    LoggerWithSink logger(FwLogLevel::Info);
    const std::string directory = tests_common::make_scratch_directory("wal_following_application_value");
    WalFollowingPositions positions;

    const ServiceRegistry owner_registry;
    auto owner_reactor = std::make_unique<Reactor>(reactor_configuration(), owner_registry, logger.logger);
    owner_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, owner_thread_id);
    // No records after the first: the committed position stays commit_lag records behind the last written.
    auto owner = ApplicationThread::create<OwnerThread>(logger.logger, *owner_reactor, directory, positions, initial_records, 0, commit_lag);
    owner->value_from_wal.store(true, std::memory_order_release);
    const WalApplicationValueReader reader = [ceiling](int64_t seq_no, const WalEntryContents& /*entry*/) -> std::optional<int64_t> {
        if (seq_no % 7 != 0 || seq_no > ceiling) {
            return std::nullopt;
        }
        return seq_no;
    };
    auto reading = ApplicationThread::create<WalReadingThread>(logger.logger, *owner_reactor, "WalReadingThread", reading_thread_id, make_queue_config(),
                                                               make_allocator_config("ReadingPool"), owner_thread_id, directory, positions,
                                                               std::vector<WalRecordConverter>{record_converter()}, reader);
    owner_reactor->register_thread(owner);
    owner_reactor->register_thread(reading);
    ThreadWithJoinTimeout owner_reactor_thread([&]() { owner_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return owner_reactor->is_initialized(); }, timeout));
    ASSERT_TRUE(wait_for([&]() { return owner->written.load(std::memory_order_acquire) >= initial_records; }, timeout));
    const uint16_t port = owner_reactor->get_inbound_listener_port(0);

    ServiceRegistry follower_registry;
    follower_registry.add("owner", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});
    auto follower_reactor = std::make_unique<Reactor>(reactor_configuration(), follower_registry, logger.logger);
    auto follower = ApplicationThread::create<FollowerThread>(logger.logger, *follower_reactor, ThreadID{1}, "committed", &owner->committed);
    follower_reactor->register_thread(follower);
    ThreadWithJoinTimeout follower_reactor_thread([&]() { follower_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return follower->started_application_value.load(std::memory_order_acquire) >= 0; }, timeout));
    EXPECT_EQ(follower->started_application_value.load(), expected);

    follower_reactor->shutdown("test complete");
    owner_reactor->shutdown("test complete");
    if (follower_reactor_thread.joinable()) {
        follower_reactor_thread.join();
    }
    if (owner_reactor_thread.joinable()) {
        owner_reactor_thread.join();
    }
    tests_common::remove_scratch_directory(directory);
}

} // un-named namespace

// 60,000 records are written and 59,975 committed. The highest seventh record committed is 59,969; 59,976 and later
// are written but not committed, and must not be read.
TEST(WalFollowingIntegrationTest, TheApplicationValueIsTheHighestTheNewestCommittedRecordsGive) {
    the_reading_thread_reads_the_application_value(std::numeric_limits<int64_t>::max(), 59'969);
}

// Only records up to 1,000 give a value, and they are in the first segment, so the reading thread reads back to it.
TEST(WalFollowingIntegrationTest, TheApplicationValueIsReadFromAnOlderSegmentWhenTheNewestGivesNone) {
    the_reading_thread_reads_the_application_value(1000, 994);
}

namespace {

// Writes answer_records records, each carrying one byte, its number modulo 5, and commits all but the last
// answer_commit_lag. When a requester connects, asks the reading thread to answer it with the records an answerer
// chooses: those whose byte is 0, every fifth.
constexpr int64_t answer_records = 60'000; // more than one segment
constexpr int64_t answer_commit_lag = 25;

class AnsweringOwnerThread : public ApplicationThread {
  public:
    std::atomic<bool> ready{false};
    std::atomic<int64_t> answered_records{-1};

    // A second answer, asked for at once after the first, for the records after second_after up to second_through; none
    // when second_after is negative. The first answer is number 7 and the second is number second_answer_id.
    AnsweringOwnerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, std::string directory, WalFollowingPositions& positions, int64_t after,
                         int64_t through, int64_t keep_newest, int64_t skip_newest, int64_t second_after = -1, int64_t second_through = 0,
                         uint64_t second_answer_id = 8)
        : ApplicationThread(token, logger, reactor, "OwnerThread", owner_thread_id, make_queue_config(), make_allocator_config("OwnerPool"),
                            ApplicationThreadConfiguration{})
        , directory_(std::move(directory))
        , positions_(positions)
        , after_(after)
        , through_(through)
        , keep_newest_(keep_newest)
        , skip_newest_(skip_newest)
        , second_after_(second_after)
        , second_through_(second_through)
        , second_answer_id_(second_answer_id) {}

    // Answers for this many other recipients, asked for at once after the rest, each for the records after others_after up
    // to others_through. Set before the thread is started.
    static constexpr uint64_t first_other_answer_id = 100;
    static constexpr int64_t others_after = 59'000;
    static constexpr int64_t others_through = 59'500;
    // Each batch of the first recipient's answers is ended by a message, and the next is sent only once the test says that it
    // was taken. Set before the thread is started.
    void pace_first_recipient() {
        paced_ = true;
    }
    std::atomic<int> batches_ended{0};
    std::atomic<int> batches_taken{0};             // raised by the test
    std::atomic<bool> stop_first_recipient{false}; // set by the test
    std::atomic<bool> stop_first_answer{false};    // set by the test
    void ask_for_other_recipients(int count) {
        other_recipients_ = count;
    }

  protected:
    void on_timer_event(TimerID /*id*/) override {
        if (stop_first_recipient.exchange(false)) {
            auto stop = std::make_unique<WalReadingCommand>();
            stop->kind = WalReadingCommand::Kind::StopAnswers;
            stop->recipient = "first recipient";
            post_message(reading_thread_id, carry(get_thread_id(), std::move(stop)));
            // As when the member logs on again: a short answer for the same recipient, which fits in one batch.
            ask(requester_, 9, others_after, others_through, 0, 0);
        }
        if (stop_first_answer.exchange(false)) {
            // Another answer for the same recipient waits behind the first, which alone is stopped.
            ask(requester_, 9, others_after, others_through, 0, 0);
            auto stop = std::make_unique<WalReadingCommand>();
            stop->kind = WalReadingCommand::Kind::StopAnswer;
            stop->answer_id = 7;
            post_message(reading_thread_id, carry(get_thread_id(), std::move(stop)));
        }
        while (passed_on_ < batches_taken.load(std::memory_order_acquire)) {
            ++passed_on_;
            auto taken = std::make_unique<WalReadingCommand>();
            taken->kind = WalReadingCommand::Kind::BatchTaken;
            taken->answer_id = 7;
            post_message(reading_thread_id, carry(get_thread_id(), std::move(taken)));
        }
    }

    void on_initial_event() override {
        wal_.open(directory_, segment_size);
        for (int64_t seq_no = 1; seq_no <= answer_records; ++seq_no) {
            const auto byte = static_cast<uint8_t>(seq_no % 5);
            wal_.append(seq_no, 1, &byte, 1, 0, 1);
        }
        positions_.publish_written(answer_records, wal_.write_position());
        positions_.publish_committed(answer_records - answer_commit_lag);
        start_timer(create_timer(TimerType(TimerType::Recurring)), std::chrono::microseconds{1000});
        ready.store(true, std::memory_order_release);
    }

    void on_connection_established(ConnectionID id) override {
        requester_ = id;
        ask(id, 7, after_, through_, keep_newest_, skip_newest_);
        if (second_after_ >= 0) {
            ask(id, second_answer_id_, second_after_, second_through_, 0, 0);
        }
        for (int other = 0; other < other_recipients_; ++other) {
            ask(id, first_other_answer_id + static_cast<uint64_t>(other), others_after, others_through, 0, 0, "other recipient " + std::to_string(other));
        }
    }

    void on_itc_message(const EventMessage& message) override {
        const std::unique_ptr<WalReadingReport> report = take_carried<WalReadingReport>(message);
        if (report != nullptr && report->kind == WalReadingReport::Kind::Answered && report->answer_id == 7) {
            answered_records.store(report->records_sent, std::memory_order_release);
        }
    }

  private:
    void ask(ConnectionID id, uint64_t answer_id, int64_t after, int64_t through, int64_t keep_newest, int64_t skip_newest,
             const std::string& recipient = "first recipient") {
        auto answerer = std::make_shared<WalAnswerer>();
        answerer->select = [](int64_t /*seq_no*/, const WalEntryContents& entry, std::vector<uint8_t>& kept) {
            kept.clear();
            return entry.size == 1 && entry.bytes[0] == 0;
        };
        answerer->encode_record = [](const WalAnswerRecord& record, std::vector<uint8_t>& out) {
            encode_record(record.seq_no, out);
            return WalAck::message_pdu_id;
        };
        // The close carries the number of records sent, and is sent as record 0.
        answerer->encode_close = [](const WalAnswerSummary& summary, std::vector<uint8_t>& out) {
            encode_record(summary.records_sent, out);
            return WalAck::message_pdu_id;
        };
        answerer->encode_open = [](std::vector<uint8_t>& out) {
            encode_record(0, out);
            return WalFollowStarted::message_pdu_id;
        };
        if (paced_ && recipient == "first recipient") {
            answerer->encode_batch_end = [this](uint64_t /*answer_id*/, std::vector<uint8_t>& out) {
                batches_ended.fetch_add(1);
                encode_record(0, out);
                return WalHeldReply::message_pdu_id;
            };
        }
        auto command = std::make_unique<WalReadingCommand>();
        command->kind = WalReadingCommand::Kind::Answer;
        command->connection = id;
        command->after_seq_no = after;
        command->through_seq_no = through;
        command->keep_newest = keep_newest;
        command->skip_newest = skip_newest;
        command->answer_id = answer_id;
        command->recipient = recipient;
        command->answerer = std::move(answerer);
        command->limit = FollowerLimit::LastCommitted;
        post_message(reading_thread_id, carry(get_thread_id(), std::move(command)));
    }
    std::string directory_;
    WalFollowingPositions& positions_;
    int64_t after_;
    int64_t through_;
    int64_t keep_newest_;
    int64_t skip_newest_;
    int64_t second_after_;
    int64_t second_through_;
    uint64_t second_answer_id_;
    int other_recipients_{0};
    ConnectionID requester_;
    bool paced_{false};
    int passed_on_{0};
    Wal wal_;
};

// Connects to the owner and keeps the number of every record it is sent, and the count the closing message gives.
class RequesterThread : public ApplicationThread {
  public:
    std::atomic<bool> closed{false};
    std::atomic<int64_t> close_count{-1};
    std::vector<int64_t> received; // read only once closed is true
    std::atomic<size_t> received_so_far{0};
    std::vector<size_t> received_before_open; // how many records had come when each opening message did; read only once closed is true
    std::vector<int64_t> close_counts;        // the count each closing message gave, in the order they came; read only once closed is true

    // closed becomes true once @p answers closing messages have arrived; close_count is the first one's count.
    RequesterThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, int answers = 1)
        : ApplicationThread(token, logger, reactor, "RequesterThread", ThreadID{1}, make_queue_config(), make_allocator_config("RequesterPool"),
                            ApplicationThreadConfiguration{})
        , answers_(answers) {}

  protected:
    void on_initial_event() override {
        connect_to_service("owner");
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        if (message.pdu_id() == WalFollowStarted::message_pdu_id) {
            received_before_open.push_back(received.size());
            return;
        }
        if (message.pdu_id() != WalAck::message_pdu_id) {
            return;
        }
        if (message.seq_no() != 0) {
            received.push_back(message.seq_no());
            received_so_far.store(received.size(), std::memory_order_release);
            return;
        }
        BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().capacity());
        size_t consumed = 0;
        size_t arena_needed = 0;
        WalAckView close{};
        ++closes_;
        if (decode(close, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
            close_counts.push_back(close.seq_no);
            if (closes_ == 1) {
                close_count.store(close.seq_no, std::memory_order_release);
            }
        }
        if (closes_ == answers_) {
            closed.store(true, std::memory_order_release);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    int answers_;
    int closes_{0};
};

// Runs one answer, and checks that the requester is sent exactly @p expected, oldest first, then a close giving its count.
void the_reading_thread_answers(int64_t after, int64_t through, int64_t keep_newest, int64_t skip_newest, const std::vector<int64_t>& expected,
                                int64_t second_after = -1, int64_t second_through = 0, const std::vector<int64_t>& second_expected = {}) {
    const std::chrono::milliseconds timeout{30'000};
    LoggerWithSink logger(FwLogLevel::Info);
    const std::string directory = tests_common::make_scratch_directory("wal_following_answer");
    WalFollowingPositions positions;

    const ServiceRegistry owner_registry;
    auto owner_reactor = std::make_unique<Reactor>(reactor_configuration(), owner_registry, logger.logger);
    owner_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, owner_thread_id);
    auto owner = ApplicationThread::create<AnsweringOwnerThread>(logger.logger, *owner_reactor, directory, positions, after, through, keep_newest, skip_newest,
                                                                 second_after, second_through);
    auto reading = ApplicationThread::create<WalReadingThread>(logger.logger, *owner_reactor, "WalReadingThread", reading_thread_id, make_queue_config(),
                                                               make_allocator_config("ReadingPool"), owner_thread_id, directory, positions,
                                                               std::vector<WalRecordConverter>{record_converter()}, WalApplicationValueReader{});
    owner_reactor->register_thread(owner);
    owner_reactor->register_thread(reading);
    ThreadWithJoinTimeout owner_reactor_thread([&]() { owner_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return owner_reactor->is_initialized(); }, timeout));
    ASSERT_TRUE(wait_for([&]() { return owner->ready.load(std::memory_order_acquire); }, timeout));
    const uint16_t port = owner_reactor->get_inbound_listener_port(0);

    ServiceRegistry requester_registry;
    requester_registry.add("owner", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});
    auto requester_reactor = std::make_unique<Reactor>(reactor_configuration(), requester_registry, logger.logger);
    auto requester = ApplicationThread::create<RequesterThread>(logger.logger, *requester_reactor, second_after >= 0 ? 2 : 1);
    requester_reactor->register_thread(requester);
    ThreadWithJoinTimeout requester_reactor_thread([&]() { requester_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return requester->closed.load(std::memory_order_acquire); }, timeout)) << "the answer was never closed";
    EXPECT_TRUE(wait_for([&]() { return owner->answered_records.load(std::memory_order_acquire) >= 0; }, timeout)) << "the answer was never reported";
    if (requester->closed.load(std::memory_order_acquire)) {
        // A second answer's records follow every record of the first: the answers are not mixed.
        std::vector<int64_t> all = expected;
        all.insert(all.end(), second_expected.begin(), second_expected.end());
        EXPECT_EQ(requester->received.size(), all.size());
        EXPECT_TRUE(requester->received == all) << "the records sent are not exactly those expected, oldest first, each answer whole and in turn";
        EXPECT_EQ(requester->close_count.load(), static_cast<int64_t>(expected.size()));
        std::vector<size_t> opened_after{0};
        if (second_after >= 0) {
            opened_after.push_back(expected.size());
        }
        EXPECT_EQ(requester->received_before_open, opened_after) << "an answer's opening message did not come just before its first record";
    }
    EXPECT_EQ(owner->answered_records.load(), static_cast<int64_t>(expected.size()));

    requester_reactor->shutdown("test complete");
    owner_reactor->shutdown("test complete");
    if (requester_reactor_thread.joinable()) {
        requester_reactor_thread.join();
    }
    if (owner_reactor_thread.joinable()) {
        owner_reactor_thread.join();
    }
    tests_common::remove_scratch_directory(directory);
}

// Asks for two answers with the same number, and checks that the reading thread refuses the second by stopping the owner's
// reactor for a failure. The first answer is the whole day, read across every segment, so it is still open when the second
// arrives: the second is posted straight after it, and reading the first segment alone takes far longer than that.
void the_reading_thread_refuses_a_repeated_answer_number() {
    const std::chrono::milliseconds timeout{30'000};
    LoggerWithSink logger(FwLogLevel::Info);
    const std::string directory = tests_common::make_scratch_directory("wal_following_repeated_answer");
    WalFollowingPositions positions;

    const ServiceRegistry owner_registry;
    auto owner_reactor = std::make_unique<Reactor>(reactor_configuration(), owner_registry, logger.logger);
    owner_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, owner_thread_id);
    // Both answers are for every record from the start of the day, with no fixed end, no limit on how many, and none left out.
    constexpr int64_t after_none = 0;
    constexpr int64_t through_the_newest = 0;
    constexpr int64_t keep_every_one = 0;
    constexpr int64_t skip_none = 0;
    constexpr uint64_t first_answer_id = 7;
    auto owner = ApplicationThread::create<AnsweringOwnerThread>(logger.logger, *owner_reactor, directory, positions, after_none, through_the_newest,
                                                                 keep_every_one, skip_none, after_none, through_the_newest, first_answer_id);
    auto reading = ApplicationThread::create<WalReadingThread>(logger.logger, *owner_reactor, "WalReadingThread", reading_thread_id, make_queue_config(),
                                                               make_allocator_config("ReadingPool"), owner_thread_id, directory, positions,
                                                               std::vector<WalRecordConverter>{record_converter()}, WalApplicationValueReader{});
    owner_reactor->register_thread(owner);
    owner_reactor->register_thread(reading);
    std::atomic<int> owner_status{-1};
    ThreadWithJoinTimeout owner_reactor_thread([&]() { owner_status.store(owner_reactor->run(), std::memory_order_release); });
    ASSERT_TRUE(wait_for([&]() { return owner_reactor->is_initialized(); }, timeout));
    ASSERT_TRUE(wait_for([&]() { return owner->ready.load(std::memory_order_acquire); }, timeout));
    const uint16_t port = owner_reactor->get_inbound_listener_port(0);

    ServiceRegistry requester_registry;
    requester_registry.add("owner", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});
    auto requester_reactor = std::make_unique<Reactor>(reactor_configuration(), requester_registry, logger.logger);
    auto requester = ApplicationThread::create<RequesterThread>(logger.logger, *requester_reactor, 2);
    requester_reactor->register_thread(requester);
    ThreadWithJoinTimeout requester_reactor_thread([&]() { requester_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return owner_status.load(std::memory_order_acquire) >= 0; }, timeout)) << "the owner's reactor never stopped";
    EXPECT_EQ(owner_status.load(std::memory_order_acquire), Reactor::stopped_for_a_failure_status);
    EXPECT_FALSE(requester->closed.load(std::memory_order_acquire)) << "both answers were closed, so the repeated number was not refused";

    requester_reactor->shutdown("test complete");
    owner_reactor->shutdown("test complete");
    if (requester_reactor_thread.joinable()) {
        requester_reactor_thread.join();
    }
    if (owner_reactor_thread.joinable()) {
        owner_reactor_thread.join();
    }
    tests_common::remove_scratch_directory(directory);
}

// Asks for the whole day for one recipient, then for a short range for each of @p others other recipients. The others must
// not wait for the first: every one of them is closed before it is. Everyone must be sent every record chosen for it.
void answers_for_other_recipients_do_not_wait(int others, const std::vector<int64_t>& whole_day, const std::vector<int64_t>& short_range) {
    const std::chrono::milliseconds timeout{30'000};
    LoggerWithSink logger(FwLogLevel::Info);
    const std::string directory = tests_common::make_scratch_directory("wal_following_other_recipients");
    WalFollowingPositions positions;

    const ServiceRegistry owner_registry;
    auto owner_reactor = std::make_unique<Reactor>(reactor_configuration(), owner_registry, logger.logger);
    owner_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, owner_thread_id);
    constexpr int64_t after_none = 0;
    constexpr int64_t through_the_newest = 0;
    constexpr int64_t keep_every_one = 0;
    constexpr int64_t skip_none = 0;
    auto owner = ApplicationThread::create<AnsweringOwnerThread>(logger.logger, *owner_reactor, directory, positions, after_none, through_the_newest,
                                                                 keep_every_one, skip_none);
    owner->ask_for_other_recipients(others);
    auto reading = ApplicationThread::create<WalReadingThread>(logger.logger, *owner_reactor, "WalReadingThread", reading_thread_id, make_queue_config(),
                                                               make_allocator_config("ReadingPool"), owner_thread_id, directory, positions,
                                                               std::vector<WalRecordConverter>{record_converter()}, WalApplicationValueReader{});
    owner_reactor->register_thread(owner);
    owner_reactor->register_thread(reading);
    ThreadWithJoinTimeout owner_reactor_thread([&]() { owner_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return owner_reactor->is_initialized(); }, timeout));
    ASSERT_TRUE(wait_for([&]() { return owner->ready.load(std::memory_order_acquire); }, timeout));
    const uint16_t port = owner_reactor->get_inbound_listener_port(0);

    ServiceRegistry requester_registry;
    requester_registry.add("owner", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});
    auto requester_reactor = std::make_unique<Reactor>(reactor_configuration(), requester_registry, logger.logger);
    auto requester = ApplicationThread::create<RequesterThread>(logger.logger, *requester_reactor, others + 1);
    requester_reactor->register_thread(requester);
    ThreadWithJoinTimeout requester_reactor_thread([&]() { requester_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return requester->closed.load(std::memory_order_acquire); }, timeout)) << "not every answer was closed";
    if (requester->closed.load(std::memory_order_acquire)) {
        std::vector<int64_t> closes_expected(static_cast<size_t>(others), static_cast<int64_t>(short_range.size()));
        closes_expected.push_back(static_cast<int64_t>(whole_day.size()));
        EXPECT_TRUE(requester->close_counts == closes_expected) << "the long answer, asked for first, was not the last to be closed, or one was not whole";
        std::vector<int64_t> all = whole_day;
        for (int other = 0; other < others; ++other) {
            all.insert(all.end(), short_range.begin(), short_range.end());
        }
        std::sort(all.begin(), all.end());
        std::vector<int64_t> received = requester->received;
        std::sort(received.begin(), received.end());
        EXPECT_TRUE(received == all) << "a record was missing, or sent too often";
        // The records only the long answer sends still came oldest first.
        std::vector<int64_t> only_long;
        std::copy_if(requester->received.begin(), requester->received.end(), std::back_inserter(only_long),
                     [&short_range](int64_t seq_no) { return seq_no < short_range.front(); });
        EXPECT_TRUE(std::is_sorted(only_long.begin(), only_long.end()));
    }

    requester_reactor->shutdown("test complete");
    owner_reactor->shutdown("test complete");
    if (requester_reactor_thread.joinable()) {
        requester_reactor_thread.join();
    }
    if (owner_reactor_thread.joinable()) {
        owner_reactor_thread.join();
    }
    tests_common::remove_scratch_directory(directory);
}

// Asks for the whole day, and while that is being sent has it stopped and asks for @p short_range for the same recipient.
// Everything that arrives after the second answer's opening message must belong to the second answer.
void nothing_of_a_stopped_answer_follows_the_opening_of_the_next(const std::vector<int64_t>& whole_day, const std::vector<int64_t>& short_range) {
    const std::chrono::milliseconds timeout{30'000};
    LoggerWithSink logger(FwLogLevel::Info);
    const std::string directory = tests_common::make_scratch_directory("wal_following_stopped_while_sending");
    WalFollowingPositions positions;

    const ServiceRegistry owner_registry;
    auto owner_reactor = std::make_unique<Reactor>(reactor_configuration(), owner_registry, logger.logger);
    owner_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, owner_thread_id);
    constexpr int64_t after_none = 0;
    constexpr int64_t through_the_newest = 0;
    constexpr int64_t keep_every_one = 0;
    constexpr int64_t skip_none = 0;
    auto owner = ApplicationThread::create<AnsweringOwnerThread>(logger.logger, *owner_reactor, directory, positions, after_none, through_the_newest,
                                                                 keep_every_one, skip_none);
    auto reading = ApplicationThread::create<WalReadingThread>(logger.logger, *owner_reactor, "WalReadingThread", reading_thread_id, make_queue_config(),
                                                               make_allocator_config("ReadingPool"), owner_thread_id, directory, positions,
                                                               std::vector<WalRecordConverter>{record_converter()}, WalApplicationValueReader{});
    owner_reactor->register_thread(owner);
    owner_reactor->register_thread(reading);
    ThreadWithJoinTimeout owner_reactor_thread([&]() { owner_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return owner_reactor->is_initialized(); }, timeout));
    ASSERT_TRUE(wait_for([&]() { return owner->ready.load(std::memory_order_acquire); }, timeout));
    const uint16_t port = owner_reactor->get_inbound_listener_port(0);

    ServiceRegistry requester_registry;
    requester_registry.add("owner", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});
    auto requester_reactor = std::make_unique<Reactor>(reactor_configuration(), requester_registry, logger.logger);
    auto requester = ApplicationThread::create<RequesterThread>(logger.logger, *requester_reactor);
    requester_reactor->register_thread(requester);
    ThreadWithJoinTimeout requester_reactor_thread([&]() { requester_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return requester->received_so_far.load(std::memory_order_acquire) > 0; }, timeout));
    owner->stop_first_recipient.store(true);
    EXPECT_TRUE(wait_for([&]() { return requester->closed.load(std::memory_order_acquire); }, timeout)) << "the second answer was never closed";
    if (requester->closed.load(std::memory_order_acquire)) {
        EXPECT_EQ(requester->received_before_open.size(), 2U) << "each answer has one opening message";
        const size_t of_the_first = requester->received_before_open.back();
        EXPECT_LT(of_the_first, whole_day.size()) << "the first answer had ended before it was stopped, so this shows nothing";
        const std::vector<int64_t> after_the_opening(requester->received.begin() + static_cast<std::ptrdiff_t>(of_the_first), requester->received.end());
        EXPECT_TRUE(after_the_opening == short_range) << after_the_opening.size() << " record(s) followed the second answer's opening message, and it has "
                                                      << short_range.size();
    }

    requester_reactor->shutdown("test complete");
    owner_reactor->shutdown("test complete");
    if (requester_reactor_thread.joinable()) {
        requester_reactor_thread.join();
    }
    if (owner_reactor_thread.joinable()) {
        owner_reactor_thread.join();
    }
    tests_common::remove_scratch_directory(directory);
}

// What the test does with the first recipient once its first batch has been sent and not taken.
enum class FirstRecipient : int8_t { TakesEveryBatch, Goes, HasItsFirstAnswerStopped };

// Asks for the whole day for a first recipient, whose batches are sent only as the test says they are taken, and for a short
// range for another. While the first takes nothing it must be sent nothing more, and the other must be answered in full.
void a_recipient_is_sent_a_batch_only_when_it_has_taken_the_last(FirstRecipient then, const std::vector<int64_t>& whole_day,
                                                                 const std::vector<int64_t>& short_range) {
    const std::chrono::milliseconds timeout{30'000};
    LoggerWithSink logger(FwLogLevel::Info);
    const std::string directory = tests_common::make_scratch_directory("wal_following_paced");
    WalFollowingPositions positions;

    const ServiceRegistry owner_registry;
    auto owner_reactor = std::make_unique<Reactor>(reactor_configuration(), owner_registry, logger.logger);
    owner_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, owner_thread_id);
    constexpr int64_t after_none = 0;
    constexpr int64_t through_the_newest = 0;
    constexpr int64_t keep_every_one = 0;
    constexpr int64_t skip_none = 0;
    auto owner = ApplicationThread::create<AnsweringOwnerThread>(logger.logger, *owner_reactor, directory, positions, after_none, through_the_newest,
                                                                 keep_every_one, skip_none);
    owner->pace_first_recipient();
    owner->ask_for_other_recipients(1);
    auto reading = ApplicationThread::create<WalReadingThread>(logger.logger, *owner_reactor, "WalReadingThread", reading_thread_id, make_queue_config(),
                                                               make_allocator_config("ReadingPool"), owner_thread_id, directory, positions,
                                                               std::vector<WalRecordConverter>{record_converter()}, WalApplicationValueReader{});
    owner_reactor->register_thread(owner);
    owner_reactor->register_thread(reading);
    ThreadWithJoinTimeout owner_reactor_thread([&]() { owner_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return owner_reactor->is_initialized(); }, timeout));
    ASSERT_TRUE(wait_for([&]() { return owner->ready.load(std::memory_order_acquire); }, timeout));
    const uint16_t port = owner_reactor->get_inbound_listener_port(0);

    ServiceRegistry requester_registry;
    requester_registry.add("owner", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});
    auto requester_reactor = std::make_unique<Reactor>(reactor_configuration(), requester_registry, logger.logger);
    auto requester = ApplicationThread::create<RequesterThread>(logger.logger, *requester_reactor, 2);
    requester_reactor->register_thread(requester);
    ThreadWithJoinTimeout requester_reactor_thread([&]() { requester_reactor->run(); });

    // The other recipient is answered in full while the first has taken nothing.
    EXPECT_TRUE(wait_for([&]() { return requester->close_count.load(std::memory_order_acquire) >= 0; }, timeout)) << "the other recipient was kept waiting";
    EXPECT_EQ(requester->close_count.load(std::memory_order_acquire), static_cast<int64_t>(short_range.size()));
    EXPECT_TRUE(wait_for([&]() { return owner->batches_ended.load() == 1; }, timeout));
    // Long enough for the whole day to have been sent, had the reading thread not waited: that takes well under this.
    static_cast<void>(wait_for([&]() { return owner->batches_ended.load() > 1; }, std::chrono::milliseconds{500}));
    EXPECT_EQ(owner->batches_ended.load(), 1) << "a second batch was sent although the first was not taken";

    std::vector<int64_t> all = short_range;
    if (then == FirstRecipient::TakesEveryBatch) {
        EXPECT_TRUE(wait_for(
            [&]() {
                owner->batches_taken.store(owner->batches_ended.load(), std::memory_order_release);
                return requester->closed.load(std::memory_order_acquire);
            },
            timeout))
            << "the first recipient's answer was never closed";
        all.insert(all.end(), whole_day.begin(), whole_day.end());
    } else {
        (then == FirstRecipient::Goes ? owner->stop_first_recipient : owner->stop_first_answer).store(true);
        EXPECT_TRUE(wait_for([&]() { return requester->closed.load(std::memory_order_acquire); }, timeout))
            << "the answer asked for after the recipient's earlier one was stopped was never closed";
        all.insert(all.end(), whole_day.begin(), whole_day.begin() + WalReadingThread::records_per_batch);
        all.insert(all.end(), short_range.begin(), short_range.end());
        EXPECT_EQ(owner->answered_records.load(), -1) << "an answer that was stopped was reported as answered";
    }
    if (requester->closed.load(std::memory_order_acquire)) {
        std::sort(all.begin(), all.end());
        std::vector<int64_t> received = requester->received;
        std::sort(received.begin(), received.end());
        EXPECT_TRUE(received == all) << "a record was missing, or sent too often";
    }

    requester_reactor->shutdown("test complete");
    owner_reactor->shutdown("test complete");
    if (requester_reactor_thread.joinable()) {
        requester_reactor_thread.join();
    }
    if (owner_reactor_thread.joinable()) {
        owner_reactor_thread.join();
    }
    tests_common::remove_scratch_directory(directory);
}

// Every fifth record from @p first to @p last.
std::vector<int64_t> fifths(int64_t first, int64_t last) {
    std::vector<int64_t> numbers;
    for (int64_t seq_no = first; seq_no <= last; seq_no += 5) {
        numbers.push_back(seq_no);
    }
    return numbers;
}

} // un-named namespace

// The whole day: every fifth record committed, read back across every segment and sent in many batches, oldest first.
// 59,980 and later are written but not committed, and must not be sent.
TEST(WalFollowingIntegrationTest, AnAnswerReachingBackToTheStartSendsEveryChosenCommittedRecordOldestFirst) {
    the_reading_thread_answers(0, 0, 0, 0, fifths(5, 59'975));
}

// As a member's resend asks: the newest 3,000 chosen, of which the newest 10 are left out.
TEST(WalFollowingIntegrationTest, AnAnswerKeepsTheNewestAskedForAndLeavesOutTheNewestToSkip) {
    the_reading_thread_answers(1000, 0, 3000, 10, fifths(59'975 - (5 * 2999), 59'975 - (5 * 10)));
}

// Two answers asked for one after the other are sent one after the other: a large one, read across every segment and sent
// in many batches, then a small one from the newest segment, which, if the two were answered together, would arrive first.
TEST(WalFollowingIntegrationTest, TwoAnswersAreSentOneAfterTheOtherInTheOrderAskedNeverMixed) {
    the_reading_thread_answers(0, 0, 0, 0, fifths(5, 59'975), 59'000, 59'500, fifths(59'005, 59'500));
}

// A short answer for another recipient, asked for after a long one, does not wait for it.
TEST(WalFollowingIntegrationTest, AnAnswerForAnotherRecipientDoesNotWaitForALongOneAskedForFirst) {
    answers_for_other_recipients_do_not_wait(1, fifths(5, 59'975), fifths(59'005, 59'500));
}

// More recipients than are sent a batch in one turn, as when a gateway dies and all its members log on again at once.
TEST(WalFollowingIntegrationTest, AnswersForManyRecipientsAreAllSentWholeAndNoneWaitsForALongOne) {
    answers_for_other_recipients_do_not_wait(40, fifths(5, 59'975), fifths(59'005, 59'500));
}

// A member that reads slowly is sent each batch only once it has taken the last, and keeps no other member waiting.
TEST(WalFollowingIntegrationTest, ARecipientIsSentABatchOnlyWhenItHasTakenTheLastAndKeepsNoOtherWaiting) {
    a_recipient_is_sent_a_batch_only_when_it_has_taken_the_last(FirstRecipient::TakesEveryBatch, fifths(5, 59'975), fifths(59'005, 59'500));
}

// A member that disconnects never says that it has taken its batch: its answer is stopped, and its next one is not kept waiting.
TEST(WalFollowingIntegrationTest, AStoppedAnswerIsNotFinishedAndTheRecipientsNextIsAnswered) {
    a_recipient_is_sent_a_batch_only_when_it_has_taken_the_last(FirstRecipient::Goes, fifths(5, 59'975), fifths(59'005, 59'500));
}

// A gateway that asks again for a member's reports has the earlier answer stopped, and that one alone: a resend waiting behind it
// for the same member is still sent.
TEST(WalFollowingIntegrationTest, StoppingOneAnswerLeavesTheRecipientsOthersToBeSent) {
    a_recipient_is_sent_a_batch_only_when_it_has_taken_the_last(FirstRecipient::HasItsFirstAnswerStopped, fifths(5, 59'975), fifths(59'005, 59'500));
}

// A gateway takes the reports that follow an answer's opening message as that answer's (docs/bug_list.md, BUG-0396).
TEST(WalFollowingIntegrationTest, NothingOfAStoppedAnswerFollowsTheOpeningOfTheNext) {
    nothing_of_a_stopped_answer_follows_the_opening_of_the_next(fifths(5, 59'975), fifths(59'005, 59'500));
}

// As a returning member's undelivered reports are: a fixed range in the middle of the day, with no limit on how many.
TEST(WalFollowingIntegrationTest, AnAnswerForAFixedRangeSendsOnlyTheChosenRecordsInIt) {
    the_reading_thread_answers(30'000, 31'000, 0, 0, fifths(30'005, 31'000));
}

// Answers are told apart by their numbers, so the reading thread refuses one asked for with the number of an answer still open.
TEST(WalFollowingIntegrationTest, AnAnswerWithTheNumberOfOneStillOpenIsRefused) {
    the_reading_thread_refuses_a_repeated_answer_number();
}

} // namespaces

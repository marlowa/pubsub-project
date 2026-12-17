#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TopicPublisher.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

#include <PublishedRecordFromEnvelope.hpp>
#include <fix_orders.hpp>
#include <leader_follower.hpp>
#include <topics.hpp>

namespace order_activity_recorder {

/// Stands in for the matching engine publisher: it serves the execution_reports and technical_events topics, both on one listener,
/// from a WAL in the form the matching engine publisher keeps.
class PublisherThread : public pubsub_itc_fw::ApplicationThread, public pubsub_itc_fw::TopicPublisherHost {
  public:
    static constexpr size_t envelope_arena_size = 64 * 1024;

    PublisherThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor, const std::string& wal_directory)
        : ApplicationThread(token, logger, reactor, "PublisherThread", pubsub_itc_fw::ThreadID{2}, pubsub_itc_fw::tests_common::make_queue_config(),
                            pubsub_itc_fw::tests_common::make_allocator_config("PublisherPool"), pubsub_itc_fw::ApplicationThreadConfiguration{})
        , reports_(
              *this, "execution_reports", [](int16_t pdu_id) { return pdu_id == pubsub_itc_fw_app::ExecutionReport::message_pdu_id; }, wal_directory, 0,
              pubsub_itc_fw::TopicPublisher::default_max_records_per_page, fix_common::make_envelope_record_reader(envelope_arena_size))
        , technical_events_(
              *this, "technical_events", [](int16_t pdu_id) { return pdu_id == pubsub_itc_fw_app::TechnicalEvent::message_pdu_id; }, wal_directory, 0,
              pubsub_itc_fw::TopicPublisher::default_max_records_per_page, fix_common::make_envelope_record_reader(envelope_arena_size)) {}

    // The last execution report the recorder has said it has finished with, or that it asked to start after.
    std::atomic<int64_t> recorder_finished_with{-1};

    // The last technical event a test appended to the WAL after the publisher started. The publisher looks every few milliseconds,
    // and serves those it has not yet served.
    std::atomic<int64_t> technical_events_appended_through{0};

    // How many times each recorder has asked for the execution_reports topic, under the name the recorder of that instance id gives.
    std::atomic<int> execution_reports_asked_for_by_recorder_1{0};
    std::atomic<int> execution_reports_asked_for_by_recorder_2{0};

    void topic_send_subscribe_ack(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeAck& ack) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicSubscribeAck::message_pdu_id, 0, ack);
    }
    void topic_send_page(pubsub_itc_fw::ConnectionID connection_id, int64_t seq_no, const pubsub_itc_fw::TopicPage& page) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicPage::message_pdu_id, seq_no, page);
    }
    void topic_send_not_leader(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicNotLeader& not_leader) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicNotLeader::message_pdu_id, 0, not_leader);
    }
    void topic_send_lagged(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicLagged& lagged) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicLagged::message_pdu_id, 0, lagged);
    }
    void topic_disconnect(pubsub_itc_fw::ConnectionID connection_id) override {
        pubsub_itc_fw::ReactorControlCommand command(pubsub_itc_fw::ReactorControlCommand::CommandTag::Disconnect);
        command.connection_id_ = connection_id;
        get_reactor().enqueue_control_command(command);
    }
    void topic_request_writable_notification(pubsub_itc_fw::ConnectionID connection_id) override {
        request_writable_notification(connection_id);
    }
    void topic_truncate_wal([[maybe_unused]] int64_t safe_seq_no) override {}

  private:
    void note_subscription(const pubsub_itc_fw::TopicSubscribeRequestView& view) {
        if (view.topic_name != "execution_reports") {
            return;
        }
        if (view.subscriber_id == "order_activity_recorder_1") {
            execution_reports_asked_for_by_recorder_1.fetch_add(1, std::memory_order_acq_rel);
        } else if (view.subscriber_id == "order_activity_recorder_2") {
            execution_reports_asked_for_by_recorder_2.fetch_add(1, std::memory_order_acq_rel);
        }
    }

  protected:
    void on_connection_writable(pubsub_itc_fw::ConnectionID id) override {
        publisher_of(id).on_connection_writable(id);
    }

    void on_connection_lost(const pubsub_itc_fw::ConnectionID& id, [[maybe_unused]] const std::string& reason) override {
        publisher_of(id).on_connection_lost(id);
        topic_of_.erase(id.get_value());
    }

    void on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) override {
        const pubsub_itc_fw::ConnectionID id = message.connection_id();
        pubsub_itc_fw::BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().capacity());
        const size_t size = static_cast<size_t>(message.payload_size());
        size_t consumed = 0;
        size_t arena_needed = 0;
        if (message.pdu_id() == pubsub_itc_fw::TopicSubscribeRequest::message_pdu_id) {
            pubsub_itc_fw::TopicSubscribeRequestView view{};
            if (pubsub_itc_fw::decode(view, message.payload(), size, consumed, arena, arena_needed)) {
                topic_of_[id.get_value()] = std::string(view.topic_name);
                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "PublisherThread: '{}' asks for the topic {}", view.subscriber_id, view.topic_name);
                note_subscription(view);
                publisher_of(id).on_subscribe_request(id, view);
                note_finished(id, view.from_seq_no);
            }
        } else if (message.pdu_id() == pubsub_itc_fw::TopicAck::message_pdu_id) {
            pubsub_itc_fw::TopicAckView view{};
            if (pubsub_itc_fw::decode(view, message.payload(), size, consumed, arena, arena_needed)) {
                publisher_of(id).on_ack(id, view);
                note_finished(id, view.last_seq_no);
            }
        }
        release_pdu_payload(message);
    }

    void on_itc_message([[maybe_unused]] const pubsub_itc_fw::EventMessage& message) override {}

    void on_app_ready_event() override {
        appended_timer_ = start_recurring_timer(std::chrono::milliseconds(5));
    }

    void on_timer_event(pubsub_itc_fw::TimerID id) override {
        if (id != appended_timer_) {
            return;
        }
        // Told of the newest record, each topic reads on from where each subscriber is, so it is enough to tell it once.
        const int64_t appended_through = technical_events_appended_through.load(std::memory_order_acquire);
        if (appended_through > told_through_) {
            reports_.notify_record_appended(appended_through, pubsub_itc_fw_app::TechnicalEvent::message_pdu_id);
            technical_events_.notify_record_appended(appended_through, pubsub_itc_fw_app::TechnicalEvent::message_pdu_id);
            told_through_ = appended_through;
        }
    }

  private:
    pubsub_itc_fw::TopicPublisher& publisher_of(const pubsub_itc_fw::ConnectionID& id) {
        return topic_of_[id.get_value()] == "technical_events" ? technical_events_ : reports_;
    }

    void note_finished(const pubsub_itc_fw::ConnectionID& id, int64_t seq_no) {
        if (topic_of_[id.get_value()] == "execution_reports") {
            recorder_finished_with.store(seq_no, std::memory_order_release);
        }
    }

    pubsub_itc_fw::TimerID appended_timer_{};
    // The newest appended record the topics have been told of.
    int64_t told_through_{0};
    std::map<int64_t, std::string> topic_of_;
    pubsub_itc_fw::TopicPublisher reports_;
    pubsub_itc_fw::TopicPublisher technical_events_;
};

} // namespaces

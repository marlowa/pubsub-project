// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file RecorderIntegrationTest.cpp
 * @brief Tests of the recorder's thread with a real publisher, over TCP, and the test implementation of the external messaging
 *        system.
 *
 * The publisher serves the execution_reports and technical_events topics from a WAL that the test writes first, in the form the
 * matching engine publisher keeps. The external messaging system belongs to the test, so it outlives a recorder that is stopped
 * and the one started after it.
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/ExternalMessage.hpp>
#include <external_messaging/ExternalMessagingProducerInterface.hpp>
#include <external_messaging/ProducerConfiguration.hpp>
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/PublishOutcome.hpp>
#include <external_messaging/StoredTestMessage.hpp>
#include <external_messaging/TestMessagingSystem.hpp>
#include <external_messaging/TestProducer.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/TopicPublisher.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalWriter.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

#include <PublishedRecordFromEnvelope.hpp>
#include <fix_orders.hpp>
#include <leader_follower.hpp>
#include <topics.hpp>

#include "OrderActivityRecorderConfiguration.hpp"
#include "RecorderThread.hpp"

namespace order_activity_recorder {

namespace {

namespace venue = pubsub_itc_fw_app;
using external_messaging::ProducerReport;
using external_messaging::PublishOutcome;
using external_messaging::StoredTestMessage;
using external_messaging::TestMessagingSystem;
using Handling = external_messaging::TestMessagingSystem::Handling;

constexpr int32_t today = 20'261'215;
constexpr size_t envelope_arena_size = 64 * 1024;

// Serves both topics on one listener.
class PublisherThread : public pubsub_itc_fw::ApplicationThread, public pubsub_itc_fw::TopicPublisherHost {
  public:
    PublisherThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor, const std::string& wal_directory)
        : ApplicationThread(token, logger, reactor, "PublisherThread", pubsub_itc_fw::ThreadID{2}, pubsub_itc_fw::tests_common::make_queue_config(),
                            pubsub_itc_fw::tests_common::make_allocator_config("PublisherPool"), pubsub_itc_fw::ApplicationThreadConfiguration{})
        , reports_(
              *this, "execution_reports", [](int16_t pdu_id) { return pdu_id == venue::ExecutionReport::message_pdu_id; }, wal_directory, 0,
              pubsub_itc_fw::TopicPublisher::default_max_records_per_page, fix_common::make_envelope_record_reader(envelope_arena_size))
        , technical_events_(
              *this, "technical_events", [](int16_t pdu_id) { return pdu_id == venue::TechnicalEvent::message_pdu_id; }, wal_directory, 0,
              pubsub_itc_fw::TopicPublisher::default_max_records_per_page, fix_common::make_envelope_record_reader(envelope_arena_size)) {}

    // The last execution report the recorder has said it has finished with, or that it asked to start after.
    std::atomic<int64_t> recorder_finished_with{-1};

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

  private:
    pubsub_itc_fw::TopicPublisher& publisher_of(const pubsub_itc_fw::ConnectionID& id) {
        return topic_of_[id.get_value()] == "technical_events" ? technical_events_ : reports_;
    }

    void note_finished(const pubsub_itc_fw::ConnectionID& id, int64_t seq_no) {
        if (topic_of_[id.get_value()] == "execution_reports") {
            recorder_finished_with.store(seq_no, std::memory_order_release);
        }
    }

    std::map<int64_t, std::string> topic_of_;
    pubsub_itc_fw::TopicPublisher reports_;
    pubsub_itc_fw::TopicPublisher technical_events_;
};

// What a ScriptedProducer has been asked to do, for the test's thread to read.
struct ProducerScript {
    std::atomic<int64_t> published{0};
    std::atomic<int64_t> positions_requested{0};
    std::atomic<int64_t> producer_number{1};
    std::unique_ptr<external_messaging::ProducerReportSender> sender;
    std::atomic<bool> ready{false};
    // How long the first publish takes. Set before the recorder starts.
    std::chrono::milliseconds first_publish_takes{0};

    void send(ProducerReport::Kind kind, int64_t from_producer, int64_t seq_no = 0) const {
        auto report = std::make_unique<ProducerReport>();
        report->kind = kind;
        report->producer_number = from_producer;
        report->trading_day = today;
        report->seq_no = seq_no;
        sender->send(std::move(report));
    }
};

// A producer that accepts everything and reports nothing. The test sends the reports, so it can send one that is out of date.
class ScriptedProducer : public external_messaging::ExternalMessagingProducerInterface {
  public:
    ScriptedProducer(ProducerScript& script, external_messaging::ProducerReportSender sender) : script_(script) {
        script_.sender = std::make_unique<external_messaging::ProducerReportSender>(sender);
        script_.ready.store(true, std::memory_order_release);
    }

    std::tuple<PublishOutcome, std::string> publish([[maybe_unused]] const external_messaging::ExternalMessage& message) override {
        if (script_.published.fetch_add(1, std::memory_order_acq_rel) == 0) {
            std::this_thread::sleep_for(script_.first_publish_takes);
        }
        return {PublishOutcome::Accepted, ""};
    }

    void request_last_stored_event([[maybe_unused]] external_messaging::DeclaredTopic topic) override {
        script_.positions_requested.fetch_add(1, std::memory_order_acq_rel);
    }

    int64_t start_again() override {
        return script_.producer_number.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    int64_t producer_number() const override {
        return script_.producer_number.load(std::memory_order_acquire);
    }

  private:
    ProducerScript& script_;
};

// One message in the sequencer's envelope, as the matching engine publisher's WAL holds it.
std::vector<uint8_t> wal_entry(int64_t seq_no, int16_t pdu_id, const std::vector<uint8_t>& payload, const std::string& comp_id) {
    venue::WalRecord envelope{};
    envelope.seq_no = seq_no;
    envelope.pdu_id = pdu_id;
    envelope.payload = venue::BytesView{payload.data(), payload.size()};
    envelope.has_sender_comp_id = !comp_id.empty();
    envelope.sender_comp_id = comp_id;
    std::vector<uint8_t> entry(pubsub_itc_fw::wal_entry_header_size + venue::encoded_size(envelope));
    pubsub_itc_fw::write_wal_entry_header(entry.data(), 1'797'235'200'000'000'000 + seq_no, 0, pdu_id);
    size_t written = 0;
    size_t needed = 0;
    EXPECT_TRUE(
        venue::encode(envelope, entry.data() + pubsub_itc_fw::wal_entry_header_size, entry.size() - pubsub_itc_fw::wal_entry_header_size, written, needed));
    return entry;
}

template <typename Message> std::vector<uint8_t> encoded(const Message& message) {
    std::vector<uint8_t> bytes(venue::encoded_size(message));
    size_t written = 0;
    size_t needed = 0;
    EXPECT_TRUE(venue::encode(message, bytes.data(), bytes.size(), written, needed));
    return bytes;
}

std::vector<uint8_t> execution_report(int64_t seq_no, venue::ExecType exec_type) {
    const std::string order_id = "ORD-" + std::to_string(seq_no);
    const std::string exec_id = "EXEC-" + std::to_string(seq_no);
    venue::ExecutionReport report{};
    report.order_id = order_id;
    report.exec_id = exec_id;
    report.exec_type = exec_type;
    report.symbol = seq_no % 2 == 0 ? "VOD" : "BARC";
    report.side = venue::Side::Buy;
    report.leaves_qty = "100";
    report.cum_qty = "0";
    report.avg_px = "0";
    report.transact_time = 1'797'235'200'000'000'000 + seq_no;
    return encoded(report);
}

// What the record with this number is. The first is the start of the day. Of every ten after it, one is an order, which is not in
// the topic, two are rejections, for which there is no event, two are cancellations, and five are new orders.
enum class RecordKind { StartOfDay, NewOrder, Rejection, Cancellation, Acceptance };

RecordKind kind_of(int64_t seq_no) {
    if (seq_no == 1) {
        return RecordKind::StartOfDay;
    }
    switch (static_cast<int>(seq_no % 10)) {
        case 3:
            return RecordKind::NewOrder;
        case 4:
        case 0:
            return RecordKind::Rejection;
        case 5:
        case 8:
            return RecordKind::Cancellation;
        default:
            return RecordKind::Acceptance;
    }
}

} // un-named namespace

class RecorderIntegrationTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<pubsub_itc_fw::tests_common::LoggerWithSink>(pubsub_itc_fw::FwLogLevel::Info);
        wal_directory_ = pubsub_itc_fw::tests_common::make_scratch_directory("order_activity_recorder_test");
        producer_.producer_identity = "venue-oar";
        producer_.topics = {"order_events"};
        producer_.confirmation_timeout = std::chrono::seconds(60);
        producer_.retry_delay = std::chrono::milliseconds(20);
        producer_.cannot_store_alarm_after = std::chrono::seconds(60);
        producer_.unconfirmed_high_watermark = 1'000'000;
        producer_.unconfirmed_low_watermark = 500'000;
    }

    void TearDown() override {
        stop_recorder();
        stop(publisher_reactor_, publisher_runner_);
        publisher_.reset();
        logger_.reset();
        pubsub_itc_fw::tests_common::remove_scratch_directory(wal_directory_);
    }

    static bool wait_for(const std::function<bool()>& condition, std::chrono::seconds limit = std::chrono::seconds(30)) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!condition()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }

    static pubsub_itc_fw::ReactorConfiguration reactor_configuration() {
        pubsub_itc_fw::ReactorConfiguration configuration{};
        configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
        configuration.shutdown_timeout_ = std::chrono::milliseconds(2000);
        configuration.connect_timeout = std::chrono::milliseconds(2000);
        configuration.metrics_configuration.enabled = false;
        return configuration;
    }

    // Writes records 1 to `last` and starts the publisher. The record numbered `unreadable`, if there is one, is not an execution
    // report although its type says so.
    void start_publisher(int64_t last, int64_t unreadable = 0) {
        {
            pubsub_itc_fw::WalWriter writer;
            writer.open(wal_directory_, 16UL * 1024UL * 1024UL, {0, 0});
            for (int64_t seq_no = 1; seq_no <= last; ++seq_no) {
                const std::vector<uint8_t> entry =
                    seq_no == unreadable ? wal_entry(seq_no, venue::ExecutionReport::message_pdu_id, {1, 2, 3}, "MEMBER1") : entry_for(seq_no);
                writer.append(seq_no, entry.data(), entry.size());
                if (seq_no != unreadable && (kind_of(seq_no) == RecordKind::Cancellation || kind_of(seq_no) == RecordKind::Acceptance)) {
                    expected_.push_back(seq_no);
                }
            }
        }
        publisher_reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration(), publisher_services_, logger_->logger);
        publisher_reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{"127.0.0.1", 0}, pubsub_itc_fw::ThreadID{2});
        publisher_ = pubsub_itc_fw::ApplicationThread::create<PublisherThread>(logger_->logger, *publisher_reactor_, wal_directory_);
        publisher_reactor_->register_thread(publisher_);
        publisher_runner_ = run(*publisher_reactor_);
        ASSERT_TRUE(wait_for([this]() { return publisher_reactor_->is_initialized(); }));
    }

    void start_recorder() {
        start_recorder([this](external_messaging::ProducerReportSender sender) {
            return std::make_unique<external_messaging::TestProducer>(system_, sender, producer_.producer_identity);
        });
    }

    void start_recorder(RecorderThread::ProducerMaker make_producer) {
        const uint16_t port = publisher_reactor_->get_inbound_listener_port(0);
        OrderActivityRecorderConfiguration config;
        config.publisher_primary_host = "127.0.0.1";
        config.publisher_primary_port = port;
        config.technical_events.primary_host = "127.0.0.1";
        config.technical_events.primary_port = port;
        config.external_messaging.producer = producer_;
        recorder_services_ = std::make_unique<pubsub_itc_fw::ServiceRegistry>();
        recorder_services_->add(RecorderThread::publisher_primary_service, pubsub_itc_fw::NetworkEndpointConfiguration{"127.0.0.1", port},
                                pubsub_itc_fw::NetworkEndpointConfiguration{});
        ASSERT_EQ(config.technical_events.register_publishers(*recorder_services_).size(), 1U);
        recorder_reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration(), *recorder_services_, logger_->logger);
        recorder_ = pubsub_itc_fw::ApplicationThread::create<RecorderThread>(logger_->logger, *recorder_reactor_, config, std::move(make_producer));
        recorder_reactor_->register_thread(recorder_);
        recorder_runner_ = run(*recorder_reactor_);
    }

    void stop_recorder() {
        stop(recorder_reactor_, recorder_runner_);
        recorder_.reset();
    }

    // Waits until as many events are stored as there should be, then gives a duplicate that should not be there time to arrive.
    bool wait_until_all_stored(size_t already_there = 0) {
        const bool stored = system_.wait_until_stored(expected_.size() + already_there, std::chrono::seconds(60));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        return stored;
    }

    // The most events that `given` reaches before it has not changed for half a second.
    size_t given_when_steady() const {
        size_t last = system_.given().size();
        auto changed_at = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - changed_at < std::chrono::milliseconds(500)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const size_t now = system_.given().size();
            if (now != last) {
                last = now;
                changed_at = std::chrono::steady_clock::now();
            }
        }
        return last;
    }

    // Does what a consumer does, which is to discard an event no later than the last, and checks that what is left is every event
    // there should be, in order. Checks too that every copy of an event, stored or not, is identical to the first.
    void expect_every_event_once_repeats_are_discarded() const {
        std::vector<int64_t> kept;
        for (const StoredTestMessage& message : system_.stored()) {
            if (message.trading_day == today && (kept.empty() || message.seq_no > kept.back())) {
                kept.push_back(message.seq_no);
            }
        }
        EXPECT_TRUE(kept == expected_) << "kept " << kept.size() << " events, and there should be " << expected_.size();
        std::map<int64_t, StoredTestMessage> first_copies;
        for (const StoredTestMessage& message : system_.given()) {
            const auto [first, inserted] = first_copies.emplace(message.seq_no, message);
            if (!inserted) {
                EXPECT_TRUE(first->second == message) << "the copies of event " << message.seq_no << " differ";
            }
        }
    }

    bool wait_until_finished_with(int64_t seq_no) const {
        return wait_for([this, seq_no]() { return publisher_->recorder_finished_with.load(std::memory_order_acquire) == seq_no; });
    }

    // Has the first event refused, and checks that it and those that arrived behind it are then published once each, in order.
    void expect_first_event_is_offered_again_after(PublishOutcome outcome, const std::string& why) {
        start_publisher(3000);
        system_.refuse_next_publish(outcome);
        start_recorder();
        ASSERT_TRUE(wait_until_all_stored());
        EXPECT_EQ(system_.given().size(), expected_.size());
        expect_every_event_once_repeats_are_discarded();
        EXPECT_TRUE(wait_until_finished_with(3000));
        EXPECT_EQ(records_containing("event 2 was refused because " + why), 1U);
    }

    size_t records_containing(const std::string& text) const {
        size_t count = 0;
        for (const std::string& record : logger_->records()) {
            count += record.find(text) != std::string::npos ? 1U : 0U;
        }
        return count;
    }

    static StoredTestMessage event_stored_before(int32_t trading_day, int64_t seq_no) {
        StoredTestMessage message;
        message.topic = "order_events";
        message.trading_day = trading_day;
        message.seq_no = seq_no;
        return message;
    }

    std::unique_ptr<pubsub_itc_fw::tests_common::LoggerWithSink> logger_;
    std::string wal_directory_;
    external_messaging::ProducerConfiguration producer_;
    TestMessagingSystem system_;
    // The records there should be an event for, in order.
    std::vector<int64_t> expected_;
    std::shared_ptr<PublisherThread> publisher_;

  private:
    static std::vector<uint8_t> entry_for(int64_t seq_no) {
        switch (kind_of(seq_no)) {
            case RecordKind::StartOfDay: {
                venue::TechnicalEvent event{};
                event.phase = venue::TradingPhase::StartOfDay;
                event.trading_day = today;
                event.reason = venue::TechnicalEventReason::Scheduled;
                return wal_entry(seq_no, venue::TechnicalEvent::message_pdu_id, encoded(event), "");
            }
            case RecordKind::NewOrder:
                return wal_entry(seq_no, venue::NewOrderSingle::message_pdu_id, {1, 2, 3}, "MEMBER1");
            case RecordKind::Rejection:
                return wal_entry(seq_no, venue::ExecutionReport::message_pdu_id, execution_report(seq_no, venue::ExecType::Rejected), "MEMBER1");
            case RecordKind::Cancellation:
                return wal_entry(seq_no, venue::ExecutionReport::message_pdu_id, execution_report(seq_no, venue::ExecType::Canceled), "MEMBER2");
            case RecordKind::Acceptance:
                break;
        }
        return wal_entry(seq_no, venue::ExecutionReport::message_pdu_id, execution_report(seq_no, venue::ExecType::New), "MEMBER1");
    }

    static std::unique_ptr<pubsub_itc_fw::ThreadWithJoinTimeout> run(pubsub_itc_fw::Reactor& reactor) {
        return std::make_unique<pubsub_itc_fw::ThreadWithJoinTimeout>([&reactor]() { reactor.run(); });
    }

    static void stop(std::unique_ptr<pubsub_itc_fw::Reactor>& reactor, std::unique_ptr<pubsub_itc_fw::ThreadWithJoinTimeout>& runner) {
        if (runner == nullptr) {
            return;
        }
        reactor->shutdown("test complete");
        runner->join();
        runner.reset();
        reactor.reset();
    }

    const pubsub_itc_fw::ServiceRegistry publisher_services_;
    std::unique_ptr<pubsub_itc_fw::Reactor> publisher_reactor_;
    std::unique_ptr<pubsub_itc_fw::ThreadWithJoinTimeout> publisher_runner_;
    std::unique_ptr<pubsub_itc_fw::ServiceRegistry> recorder_services_;
    std::unique_ptr<pubsub_itc_fw::Reactor> recorder_reactor_;
    std::shared_ptr<RecorderThread> recorder_;
    std::unique_ptr<pubsub_itc_fw::ThreadWithJoinTimeout> recorder_runner_;
};

TEST_F(RecorderIntegrationTest, EveryEventIsPublishedInOrderAndOnlyOnce) {
    start_publisher(5000);
    start_recorder();
    ASSERT_TRUE(wait_until_all_stored());
    EXPECT_EQ(system_.stored().size(), expected_.size());
    expect_every_event_once_repeats_are_discarded();
    // The last record is a rejection, which is finished with although no event is published for it.
    EXPECT_TRUE(wait_until_finished_with(5000));

    const StoredTestMessage first = system_.stored().front();
    EXPECT_EQ(first.seq_no, 2);
    EXPECT_EQ(first.trading_day, today);
    EXPECT_EQ(first.key, "VOD");
    EXPECT_EQ(first.topic, "order_events");
    EXPECT_EQ(first.schema_name, "OrderEvent");
    EXPECT_EQ(first.schema_version, 1);
}

// The events are stored, but the recorder is stopped before it is told so. The one started next asks, and goes on from there.
TEST_F(RecorderIntegrationTest, AfterARestartEventsStoredButNeverConfirmedAreFound) {
    start_publisher(2000);
    system_.set_handling(Handling::StoreWithoutConfirming);
    start_recorder();
    ASSERT_TRUE(wait_until_all_stored());
    EXPECT_EQ(publisher_->recorder_finished_with.load(std::memory_order_acquire), 0) << "a record was finished with before its event was confirmed";
    stop_recorder();

    system_.set_handling(Handling::StoreAndConfirm);
    start_recorder();
    EXPECT_TRUE(wait_until_finished_with(2000));
    EXPECT_EQ(system_.stored().size(), expected_.size()) << "events already stored were published again";
    expect_every_event_once_repeats_are_discarded();
}

// Nothing the first recorder handed over is stored, so the one started next publishes all of it again.
TEST_F(RecorderIntegrationTest, AfterARestartEventsNeverStoredArePublishedAgain) {
    start_publisher(2000);
    system_.set_handling(Handling::StoreNothing);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return system_.given().size() == expected_.size(); }));
    EXPECT_EQ(publisher_->recorder_finished_with.load(std::memory_order_acquire), 0);
    stop_recorder();
    EXPECT_TRUE(system_.stored().empty());

    system_.set_handling(Handling::StoreAndConfirm);
    start_recorder();
    ASSERT_TRUE(wait_until_all_stored());
    EXPECT_EQ(system_.given().size(), 2 * expected_.size());
    expect_every_event_once_repeats_are_discarded();
}

TEST_F(RecorderIntegrationTest, AnEventThatFailsInTheMiddleIsPublishedAgainWithEveryOneAfterIt) {
    start_publisher(20'000);
    system_.fail_message(10'002);
    start_recorder();
    ASSERT_TRUE(wait_until_all_stored());
    EXPECT_EQ(system_.stored().size(), expected_.size());
    EXPECT_GT(system_.given().size(), expected_.size()) << "nothing was published again, so the failure was not tested";
    expect_every_event_once_repeats_are_discarded();
    EXPECT_TRUE(wait_until_finished_with(20'000));
    // The recorder learns of the failure from the report of it, or from its next publish being refused, whichever comes first.
    EXPECT_EQ(records_containing("The producer is replaced"), 1U);
}

// Nothing is confirmed until the recorder has stopped reading, with most of the day still in the publisher's WAL.
TEST_F(RecorderIntegrationTest, ReadingStopsAtTheLimitOfUnconfirmedEventsAndStartsAgain) {
    start_publisher(60'000);
    producer_.unconfirmed_high_watermark = 500;
    producer_.unconfirmed_low_watermark = 250;
    system_.set_handling(Handling::StoreNothing);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return system_.given().size() > 500; }));
    const size_t given = given_when_steady();
    EXPECT_LE(given, 500U + 256U + static_cast<size_t>(RecorderThread::most_pages_waiting) * 256U);
    EXPECT_LT(given, expected_.size()) << "the recorder read everything";
    EXPECT_GE(records_containing("reading stops after record"), 1U);

    system_.set_handling(Handling::StoreAndConfirm);
    ASSERT_TRUE(wait_until_all_stored());
    EXPECT_EQ(system_.given().size(), expected_.size()) << "events were published again although none failed";
    expect_every_event_once_repeats_are_discarded();
    EXPECT_TRUE(wait_until_finished_with(60'000));
}

// The recorder is slow with the first event, so pages build up in its queue before it has reached the limit of unconfirmed events.
// They are handled after it has stopped reading, so how many there can be is limited too.
TEST_F(RecorderIntegrationTest, FewEventsArriveAfterReadingStopsHoweverSlowTheRecorderWas) {
    ProducerScript script;
    script.first_publish_takes = std::chrono::seconds(1);
    producer_.unconfirmed_high_watermark = 500;
    producer_.unconfirmed_low_watermark = 250;
    start_publisher(60'000);
    start_recorder([&script](external_messaging::ProducerReportSender sender) { return std::make_unique<ScriptedProducer>(script, sender); });
    ASSERT_TRUE(wait_for([&script]() { return script.positions_requested.load(std::memory_order_acquire) == 1; }));
    script.send(ProducerReport::Kind::NoEventStored, 1);
    ASSERT_TRUE(wait_for([&script]() { return script.published.load(std::memory_order_acquire) > 500; }));
    std::this_thread::sleep_for(std::chrono::seconds(1));
    EXPECT_LE(script.published.load(std::memory_order_acquire), 500 + 256 + RecorderThread::most_pages_waiting * 256);
    stop_recorder();
}

TEST_F(RecorderIntegrationTest, AnEventAlreadyStoredTodayIsWhereItResumes) {
    start_publisher(1000);
    // As if the events up to 501 had been stored before: only those after it should be published.
    system_.add_stored(event_stored_before(today, 501));
    std::vector<int64_t> later;
    for (const int64_t seq_no : expected_) {
        if (seq_no > 501) {
            later.push_back(seq_no);
        }
    }
    start_recorder();
    EXPECT_TRUE(wait_until_finished_with(1000));
    std::vector<int64_t> published;
    for (const StoredTestMessage& message : system_.given()) {
        published.push_back(message.seq_no);
    }
    EXPECT_EQ(published, later);
}

// The only record left is a rejection. Nothing is unconfirmed and no event will be published, so nothing later would say that it
// is finished with.
TEST_F(RecorderIntegrationTest, ARejectionOnItsOwnIsFinishedWithAtOnce) {
    start_publisher(1000);
    system_.add_stored(event_stored_before(today, 999));
    start_recorder();
    EXPECT_TRUE(wait_until_finished_with(1000));
    EXPECT_TRUE(system_.given().empty());
}

TEST_F(RecorderIntegrationTest, AnEventOfAnEarlierDayIsNotWhereItResumes) {
    start_publisher(1000);
    system_.add_stored(event_stored_before(today - 1, 500));
    start_recorder();
    ASSERT_TRUE(wait_until_all_stored(1));
    EXPECT_EQ(system_.given().size(), expected_.size());
    expect_every_event_once_repeats_are_discarded();
}

TEST_F(RecorderIntegrationTest, AnEventOfALaterDayStopsAnythingBeingPublished) {
    start_publisher(1000);
    producer_.cannot_store_alarm_after = std::chrono::milliseconds(300);
    system_.add_stored(event_stored_before(today + 1, 5));
    start_recorder();
    EXPECT_TRUE(wait_for([this]() { return records_containing("the last event stored is of trading day 20261216, which is later") >= 2; }))
        << "the error, and the alarm after it";
    EXPECT_GE(records_containing("later than the venue's trading day, 20261215"), 1U);
    EXPECT_TRUE(system_.given().empty());
}

// No report says that anything is wrong. The recorder's own limit of time is what notices.
TEST_F(RecorderIntegrationTest, EventsNotConfirmedInTimeArePublishedAgain) {
    start_publisher(2000);
    producer_.confirmation_timeout = std::chrono::milliseconds(500);
    system_.set_handling(Handling::StoreNothing);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return system_.given().size() > expected_.size(); }));
    EXPECT_GE(records_containing("the oldest unconfirmed event has waited longer than 500 ms"), 1U);
    system_.set_handling(Handling::StoreAndConfirm);
    ASSERT_TRUE(wait_until_all_stored());
    expect_every_event_once_repeats_are_discarded();
    EXPECT_TRUE(wait_until_finished_with(2000));
}

TEST_F(RecorderIntegrationTest, AnEventRefusedBecauseTheProducerIsFullIsHandedOverAgainBeforeTheLaterOnes) {
    expect_first_event_is_offered_again_after(PublishOutcome::QueueFull, "the producer holds its limit of unconfirmed events");
}

TEST_F(RecorderIntegrationTest, AnEventRefusedBecauseTheTopicIsMissingIsHandedOverAgainBeforeTheLaterOnes) {
    expect_first_event_is_offered_again_after(PublishOutcome::UnknownTopic, "the topic does not exist");
}

TEST_F(RecorderIntegrationTest, ABrokenProducerIsReplaced) {
    start_publisher(3000);
    system_.refuse_next_publish(PublishOutcome::ProducerBroken);
    start_recorder();
    ASSERT_TRUE(wait_until_all_stored());
    expect_every_event_once_repeats_are_discarded();
    EXPECT_EQ(records_containing("refused because the producer is broken"), 1U);
    EXPECT_TRUE(wait_until_finished_with(3000));
}

// A confirmation from the producer that was replaced can arrive after the recorder has handed the same events to the new one.
// Believing it would move the recorder past events that may never be stored.
TEST_F(RecorderIntegrationTest, AConfirmationFromAProducerThatWasReplacedIsIgnored) {
    ProducerScript script;
    start_publisher(1000);
    const auto all = static_cast<int64_t>(expected_.size());
    start_recorder([&script](external_messaging::ProducerReportSender sender) { return std::make_unique<ScriptedProducer>(script, sender); });
    ASSERT_TRUE(wait_for([&script]() { return script.ready.load(std::memory_order_acquire); }));
    ASSERT_TRUE(wait_for([&script]() { return script.positions_requested.load(std::memory_order_acquire) == 1; }));
    script.send(ProducerReport::Kind::NoEventStored, 1);
    ASSERT_TRUE(wait_for([&script, all]() { return script.published.load(std::memory_order_acquire) == all; }));

    script.send(ProducerReport::Kind::Failed, 1, 2);
    ASSERT_TRUE(wait_for([&script]() { return script.positions_requested.load(std::memory_order_acquire) == 2; }));
    script.send(ProducerReport::Kind::NoEventStored, 2);
    ASSERT_TRUE(wait_for([&script, all]() { return script.published.load(std::memory_order_acquire) == 2 * all; }));

    script.send(ProducerReport::Kind::ConfirmedThrough, 1, expected_.back());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(publisher_->recorder_finished_with.load(std::memory_order_acquire), 0);
    script.send(ProducerReport::Kind::ConfirmedThrough, 2, expected_.back());
    EXPECT_TRUE(wait_until_finished_with(1000));
    stop_recorder();
}

// An event that can never be accepted is not left out, so nothing after it is published either, and a person is told.
TEST_F(RecorderIntegrationTest, AnEventThatIsTooLargeStopsPublishingThere) {
    start_publisher(3000);
    producer_.cannot_store_alarm_after = std::chrono::milliseconds(300);
    system_.refuse_next_publish(PublishOutcome::TooLarge);
    start_recorder();
    EXPECT_TRUE(wait_for([this]() { return records_containing("events have not been stored in the external messaging system") == 1; }));
    EXPECT_EQ(records_containing("event 2, of"), 1U);
    EXPECT_TRUE(system_.given().empty());
    EXPECT_EQ(publisher_->recorder_finished_with.load(std::memory_order_acquire), 0);
}

TEST_F(RecorderIntegrationTest, ARecordThatDoesNotDecodeStopsPublishingThere) {
    start_publisher(3000, 2001);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return !system_.stored().empty() && system_.stored().back().seq_no == 1999; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(system_.given().back().seq_no, 1999) << "something after the record that does not decode was published";
    EXPECT_LE(publisher_->recorder_finished_with.load(std::memory_order_acquire), 2000) << "the record that does not decode was finished with";
    EXPECT_EQ(records_containing("record 2001 of the execution_reports topic is not an execution report"), 1U);
}

// The external messaging system cannot be reached when the recorder starts. It keeps asking, tells a person once, and publishes
// everything when the system is back.
TEST_F(RecorderIntegrationTest, WithTheSystemOutOfReachItWaitsAndTellsAPersonOnce) {
    start_publisher(2000);
    producer_.cannot_store_alarm_after = std::chrono::milliseconds(300);
    system_.disconnect();
    start_recorder();
    EXPECT_TRUE(wait_for([this]() { return records_containing("events have not been stored in the external messaging system") == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_TRUE(system_.given().empty());
    EXPECT_EQ(records_containing("events have not been stored in the external messaging system"), 1U);
    EXPECT_EQ(records_containing("cannot say what the last event stored is: the test disconnected the producer -- nothing"), 1U)
        << "a problem that stays the same is logged once";

    system_.connect();
    ASSERT_TRUE(wait_until_all_stored());
    expect_every_event_once_repeats_are_discarded();
    EXPECT_TRUE(wait_for([this]() { return records_containing("events can be stored in the external messaging system again") == 1; }));
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file TestProducerTest.cpp
 * @brief Tests of the implementation of the external messaging producer that other tests publish through.
 *
 * The producer belongs to a real application thread on a real reactor, which takes its reports from its own queue, so that a
 * build with ThreadSanitizer checks how they get there from the producer's thread. The test gives the application thread work by
 * passing it a function, which the thread calls when it next looks for one.
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/PublishOutcome.hpp>
#include <external_messaging/StoredTestMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

#include <external_messaging/ExternalMessage.hpp>
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/TestMessagingSystem.hpp>
#include <external_messaging/TestProducer.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

namespace external_messaging::tests {

namespace {

using Kind = ProducerReport::Kind;

constexpr int32_t today = 20'261'215;

enum class ExternalTopic : int32_t { order_events, trade_events };

std::string_view to_string(ExternalTopic topic) {
    return topic == ExternalTopic::order_events ? "order_events" : "trade_events";
}

// Owns the producer, as a publishing program's thread does, and keeps every report it is sent.
class PublishingThread : public pubsub_itc_fw::ApplicationThread {
  public:
    PublishingThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor, TestMessagingSystem& system)
        : ApplicationThread(token, logger, reactor, "PublishingThread", pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::tests_common::make_queue_config(),
                            pubsub_itc_fw::tests_common::make_allocator_config("PublishingPool"), pubsub_itc_fw::ApplicationThreadConfiguration{})
        , system_(system) {}

    // Has this thread call `work` with its producer, and waits until it has.
    void run_on_thread(std::function<void(TestProducer&)> work) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            work_ = std::move(work);
        }
        while (true) {
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                if (work_ == nullptr) {
                    return;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    [[nodiscard]] std::vector<ProducerReport> reports() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return reports_;
    }

    std::atomic<bool> ready{false};

  protected:
    void on_app_ready_event() override {
        producer_ = std::make_unique<TestProducer>(system_, ProducerReportSender(get_reactor(), get_thread_id()), "oar");
        ASSERT_EQ(producer_->start_producer(), 1);
        start_timer(create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring)), std::chrono::milliseconds(1));
        ready.store(true, std::memory_order_release);
    }

    void on_timer_event([[maybe_unused]] pubsub_itc_fw::TimerID id) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (work_ != nullptr) {
            work_(*producer_);
            work_ = nullptr;
        }
    }

    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override {
        const std::unique_ptr<ProducerReport> report = pubsub_itc_fw::take_carried<ProducerReport>(message);
        ASSERT_NE(report, nullptr);
        const std::lock_guard<std::mutex> lock(mutex_);
        reports_.push_back(*report);
    }

    void on_termination_event([[maybe_unused]] const std::string& reason) override {
        producer_.reset();
    }

  private:
    TestMessagingSystem& system_;
    std::unique_ptr<TestProducer> producer_;
    mutable std::mutex mutex_;
    std::function<void(TestProducer&)> work_;
    std::vector<ProducerReport> reports_;
};

} // un-named namespace

class TestProducerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<pubsub_itc_fw::tests_common::LoggerWithSink>(pubsub_itc_fw::FwLogLevel::Info);
        start_program();
    }

    void TearDown() override {
        stop_program();
        logger_.reset();
    }

    void start_program() {
        pubsub_itc_fw::ReactorConfiguration configuration{};
        configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
        configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
        configuration.metrics_configuration.enabled = false;
        reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(configuration, services_, logger_->logger);
        thread_ = pubsub_itc_fw::ApplicationThread::create<PublishingThread>(logger_->logger, *reactor_, system_);
        reactor_->register_thread(thread_);
        pubsub_itc_fw::Reactor& running = *reactor_;
        runner_ = std::make_unique<pubsub_itc_fw::ThreadWithJoinTimeout>([&running]() { running.run(); });
        ASSERT_TRUE(wait_for([this]() { return thread_->ready.load(std::memory_order_acquire); }));
    }

    void stop_program() {
        reactor_->shutdown("test complete");
        runner_->join();
        runner_.reset();
        thread_.reset();
        reactor_.reset();
    }

    static bool wait_for(const std::function<bool()>& condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!condition()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    // The reports of one kind that have arrived so far.
    std::vector<ProducerReport> reports_of(Kind kind) const {
        std::vector<ProducerReport> result;
        for (const ProducerReport& report : thread_->reports()) {
            if (report.kind == kind) {
                result.push_back(report);
            }
        }
        return result;
    }

    bool wait_for_report(Kind kind, size_t count = 1) {
        return wait_for([this, kind, count]() { return reports_of(kind).size() >= count; });
    }

    bool wait_until_confirmed(int64_t seq_no) {
        return wait_for([this, seq_no]() {
            const std::vector<ProducerReport> confirmed = reports_of(Kind::ConfirmedThrough);
            return !confirmed.empty() && confirmed.back().seq_no == seq_no;
        });
    }

    static std::tuple<PublishOutcome, std::string> publish_one(TestProducer& producer, int64_t seq_no, ExternalTopic topic = ExternalTopic::order_events) {
        const uint8_t payload[2] = {static_cast<uint8_t>(seq_no), 9};
        const ExternalMessage message{DeclaredTopic(topic), "ABC", payload, sizeof(payload), "OrderEvent", 3, today, seq_no};
        return producer.publish(message);
    }

    // Publishes the messages first to last, and returns how many were accepted.
    int publish(int64_t first, int64_t last) {
        int accepted = 0;
        thread_->run_on_thread([&accepted, first, last](TestProducer& producer) {
            for (int64_t seq_no = first; seq_no <= last; ++seq_no) {
                accepted += std::get<0>(publish_one(producer, seq_no)) == PublishOutcome::Accepted ? 1 : 0;
            }
        });
        return accepted;
    }

    static std::vector<int64_t> numbers_of(const std::vector<StoredTestMessage>& messages) {
        std::vector<int64_t> numbers;
        numbers.reserve(messages.size());
        for (const StoredTestMessage& message : messages) {
            numbers.push_back(message.seq_no);
        }
        return numbers;
    }

    TestMessagingSystem system_;
    const pubsub_itc_fw::ServiceRegistry services_;
    std::unique_ptr<pubsub_itc_fw::tests_common::LoggerWithSink> logger_;
    std::unique_ptr<pubsub_itc_fw::Reactor> reactor_;
    std::shared_ptr<PublishingThread> thread_;
    std::unique_ptr<pubsub_itc_fw::ThreadWithJoinTimeout> runner_;
};

TEST_F(TestProducerTest, MessagesAreStoredInOrderWithEveryFieldAndConfirmed) {
    ASSERT_EQ(publish(1, 3), 3);
    ASSERT_TRUE(wait_until_confirmed(3));
    const std::vector<StoredTestMessage> stored = system_.stored();
    ASSERT_EQ(numbers_of(stored), (std::vector<int64_t>{1, 2, 3}));
    const StoredTestMessage expected{"oar", "order_events", "ABC", {2, 9}, "OrderEvent", 3, today, 2};
    EXPECT_TRUE(stored[1] == expected);
    EXPECT_FALSE(stored[0] == expected);
    EXPECT_EQ(system_.given().size(), 3U);
    const ProducerReport last = reports_of(Kind::ConfirmedThrough).back();
    EXPECT_EQ(last.trading_day, today);
    EXPECT_EQ(last.messages_confirmed, 3);
    EXPECT_EQ(last.producer_number, 1);
    EXPECT_EQ(thread_->reports().front().kind, Kind::Connected);
}

TEST_F(TestProducerTest, ManyMessagesAreConfirmedWithNothingLostOrOutOfOrder) {
    constexpr int64_t count = 50'000;
    ASSERT_EQ(publish(1, count), count);
    ASSERT_TRUE(wait_until_confirmed(count));
    int64_t expected = 0;
    for (const int64_t seq_no : numbers_of(system_.stored())) {
        ASSERT_EQ(seq_no, ++expected);
    }
    int64_t confirmed = 0;
    for (const ProducerReport& report : reports_of(Kind::ConfirmedThrough)) {
        ASSERT_GT(report.seq_no, confirmed);
        ASSERT_EQ(report.messages_confirmed, report.seq_no);
        confirmed = report.seq_no;
    }
    EXPECT_EQ(confirmed, count);
}

TEST_F(TestProducerTest, ConfirmationsAreHeldUntilTheTestReleasesThem) {
    system_.set_handling(TestMessagingSystem::Handling::StoreWithoutConfirming);
    ASSERT_EQ(publish(1, 5), 5);
    ASSERT_TRUE(system_.wait_until_stored(5, std::chrono::seconds(10)));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_TRUE(reports_of(Kind::ConfirmedThrough).empty());
    system_.set_handling(TestMessagingSystem::Handling::StoreAndConfirm);
    ASSERT_TRUE(wait_until_confirmed(5));
    EXPECT_EQ(reports_of(Kind::ConfirmedThrough).size(), 1U);
}

TEST_F(TestProducerTest, StoringCanBeHeldAsWell) {
    system_.set_handling(TestMessagingSystem::Handling::StoreNothing);
    ASSERT_EQ(publish(1, 5), 5);
    EXPECT_FALSE(system_.wait_until_stored(1, std::chrono::milliseconds(50)));
    EXPECT_EQ(system_.given().size(), 5U);
    system_.set_handling(TestMessagingSystem::Handling::StoreAndConfirm);
    ASSERT_TRUE(wait_until_confirmed(5));
}

TEST_F(TestProducerTest, NothingIsStoredAfterAMessageThatFailedUntilTheProducerIsStartedAgain) {
    system_.set_handling(TestMessagingSystem::Handling::StoreNothing);
    system_.fail_message(3);
    ASSERT_EQ(publish(1, 5), 5);
    system_.set_handling(TestMessagingSystem::Handling::StoreAndConfirm);
    ASSERT_TRUE(wait_for_report(Kind::Failed));
    EXPECT_EQ(reports_of(Kind::Failed)[0].seq_no, 3);
    EXPECT_FALSE(reports_of(Kind::Failed)[0].reason.empty());
    EXPECT_EQ(reports_of(Kind::ConfirmedThrough).back().seq_no, 2);
    EXPECT_EQ(numbers_of(system_.stored()), (std::vector<int64_t>{1, 2}));
    EXPECT_EQ(publish(6, 6), 0) << "a broken producer accepted a message";

    int64_t number = 0;
    thread_->run_on_thread([&number](TestProducer& producer) { number = producer.start_producer(); });
    EXPECT_EQ(number, 2);
    ASSERT_EQ(publish(3, 6), 4);
    ASSERT_TRUE(wait_until_confirmed(6));
    EXPECT_EQ(numbers_of(system_.stored()), (std::vector<int64_t>{1, 2, 3, 4, 5, 6}));
    EXPECT_EQ(reports_of(Kind::ConfirmedThrough).back().producer_number, 2);
    EXPECT_EQ(reports_of(Kind::ConfirmedThrough).back().messages_confirmed, 4) << "the new producer counts from the beginning";
}

TEST_F(TestProducerTest, StartingAgainDiscardsWhatIsWaitingAndReportsCarryTheirProducersNumber) {
    ASSERT_EQ(publish(1, 2), 2);
    ASSERT_TRUE(wait_until_confirmed(2));
    system_.set_handling(TestMessagingSystem::Handling::StoreNothing);
    ASSERT_EQ(publish(3, 5), 3);
    thread_->run_on_thread([](TestProducer& producer) { EXPECT_EQ(producer.start_producer(), 2); });
    system_.set_handling(TestMessagingSystem::Handling::StoreAndConfirm);
    ASSERT_TRUE(wait_for_report(Kind::Connected, 2));
    // Message 6 is stored after anything that was left waiting, so once it is confirmed nothing else is still to come.
    ASSERT_EQ(publish(6, 6), 1);
    ASSERT_TRUE(wait_until_confirmed(6));
    EXPECT_EQ(numbers_of(system_.stored()), (std::vector<int64_t>{1, 2, 6}));
    EXPECT_EQ(reports_of(Kind::Connected)[0].producer_number, 1);
    EXPECT_EQ(reports_of(Kind::Connected)[1].producer_number, 2);
}

TEST_F(TestProducerTest, TheLastStoredEventOfEachTopicCanBeAskedFor) {
    StoredTestMessage earlier;
    earlier.topic = "order_events";
    earlier.trading_day = 20'261'214;
    earlier.seq_no = 500;
    system_.add_stored(earlier);
    thread_->run_on_thread([](TestProducer& producer) {
        producer.request_last_stored_event(DeclaredTopic(ExternalTopic::order_events));
        producer.request_last_stored_event(DeclaredTopic(ExternalTopic::trade_events));
    });
    ASSERT_TRUE(wait_for_report(Kind::LastStoredEvent));
    ASSERT_TRUE(wait_for_report(Kind::NoEventStored));
    EXPECT_EQ(reports_of(Kind::LastStoredEvent)[0].trading_day, 20'261'214);
    EXPECT_EQ(reports_of(Kind::LastStoredEvent)[0].seq_no, 500);
}

TEST_F(TestProducerTest, WhileDisconnectedNothingIsStoredAndTheLastEventIsUnknown) {
    ASSERT_TRUE(wait_for_report(Kind::Connected));
    system_.disconnect();
    ASSERT_TRUE(wait_for_report(Kind::Disconnected));
    ASSERT_EQ(publish(1, 2), 2);
    thread_->run_on_thread([](TestProducer& producer) { producer.request_last_stored_event(DeclaredTopic(ExternalTopic::order_events)); });
    ASSERT_TRUE(wait_for_report(Kind::LastStoredEventUnknown));
    EXPECT_FALSE(reports_of(Kind::LastStoredEventUnknown)[0].reason.empty());
    EXPECT_TRUE(reports_of(Kind::NoEventStored).empty()) << "a question that could not be answered was taken as an empty topic";
    EXPECT_TRUE(system_.stored().empty());
    system_.connect();
    ASSERT_TRUE(wait_until_confirmed(2));
    EXPECT_EQ(reports_of(Kind::Connected).size(), 2U);
}

TEST_F(TestProducerTest, APublishCanBeRefused) {
    for (const PublishOutcome refusal : {PublishOutcome::QueueFull, PublishOutcome::TooLarge, PublishOutcome::UnknownTopic}) {
        system_.refuse_next_publish(refusal);
        thread_->run_on_thread([refusal](TestProducer& producer) {
            const auto [outcome, reason] = publish_one(producer, 1);
            EXPECT_EQ(outcome, refusal);
            EXPECT_FALSE(reason.empty());
        });
    }
    ASSERT_EQ(publish(1, 1), 1) << "a refusal lasted for more than one publish";
    system_.refuse_next_publish(PublishOutcome::ProducerBroken);
    EXPECT_EQ(publish(2, 4), 0) << "a broken producer accepted a message";
    ASSERT_TRUE(wait_until_confirmed(1));
    EXPECT_EQ(numbers_of(system_.given()), (std::vector<int64_t>{1}));
}

TEST_F(TestProducerTest, WhileItOnlyReadsItReportsItsConnectionAndPublishesNothing) {
    system_.set_handling(TestMessagingSystem::Handling::StoreNothing);
    ASSERT_EQ(publish(1, 3), 3);
    EXPECT_EQ(system_.producers(), 1);
    thread_->run_on_thread([](TestProducer& producer) {
        EXPECT_EQ(producer.only_read(DeclaredTopic(ExternalTopic::order_events)), 2);
        EXPECT_THROW(static_cast<void>(publish_one(producer, 4)), pubsub_itc_fw::PreconditionAssertion);
    });
    EXPECT_EQ(system_.producers(), 0);
    system_.set_handling(TestMessagingSystem::Handling::StoreAndConfirm);
    ASSERT_TRUE(wait_for_report(Kind::Connected, 2));
    system_.disconnect();
    ASSERT_TRUE(wait_for_report(Kind::Disconnected));
    EXPECT_EQ(reports_of(Kind::Disconnected)[0].producer_number, 2);
    system_.connect();
    ASSERT_TRUE(wait_for_report(Kind::Connected, 3));
    EXPECT_TRUE(system_.stored().empty()) << "messages given before it went over to only reading were stored";
    thread_->run_on_thread([](TestProducer& producer) { EXPECT_EQ(producer.start_producer(), 3); });
    ASSERT_EQ(publish(1, 3), 3);
    ASSERT_TRUE(wait_until_confirmed(3));
    EXPECT_EQ(system_.most_producers_at_once(), 1);
}

TEST_F(TestProducerTest, WhatIsStoredOutlivesTheProgramThatPublishedIt) {
    system_.set_handling(TestMessagingSystem::Handling::StoreWithoutConfirming);
    ASSERT_EQ(publish(1, 4), 4);
    ASSERT_TRUE(system_.wait_until_stored(4, std::chrono::seconds(10)));
    stop_program();
    system_.set_handling(TestMessagingSystem::Handling::StoreAndConfirm);
    start_program();
    thread_->run_on_thread([](TestProducer& producer) { producer.request_last_stored_event(DeclaredTopic(ExternalTopic::order_events)); });
    ASSERT_TRUE(wait_for_report(Kind::LastStoredEvent));
    EXPECT_EQ(reports_of(Kind::LastStoredEvent)[0].seq_no, 4);
    EXPECT_TRUE(reports_of(Kind::ConfirmedThrough).empty()) << "the new program was told of the old one's messages";
}

} // namespaces

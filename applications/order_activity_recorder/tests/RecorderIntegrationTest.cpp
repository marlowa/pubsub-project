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
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/PublishOutcome.hpp>
#include <external_messaging/StoredTestMessage.hpp>
#include <external_messaging/TestMessagingSystem.hpp>
#include <external_messaging/TestProducer.hpp>
#include <pubsub_itc_fw/Reactor.hpp>

#include "DayOfRecords.hpp"
#include "RecorderThread.hpp"
#include "RecorderWithPublisherTest.hpp"

namespace order_activity_recorder {

namespace {

using external_messaging::ProducerReport;
using external_messaging::PublishOutcome;
using external_messaging::StoredTestMessage;
using external_messaging::TestMessagingSystem;
using Handling = external_messaging::TestMessagingSystem::Handling;

constexpr int32_t today = DayOfRecords::trading_day;

// What a ScriptedProducer has been asked to do, for the test's thread to read.
struct ProducerScript {
    std::atomic<int64_t> published{0};
    std::atomic<int64_t> positions_requested{0};
    std::atomic<int64_t> producer_number{0};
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

    int64_t start_producer() override {
        return script_.producer_number.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    int64_t only_read([[maybe_unused]] external_messaging::DeclaredTopic topic) override {
        return script_.producer_number.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

  private:
    ProducerScript& script_;
};

} // un-named namespace

class RecorderIntegrationTest : public RecorderWithPublisherTest {
  protected:
    void start_recorder(int instance = primary) {
        start_recorder(
            [this](external_messaging::ProducerReportSender sender) {
                return std::make_unique<external_messaging::TestProducer>(system_, sender, producer_.producer_identity);
            },
            instance);
    }

    void start_recorder(RecorderThread::ProducerMaker make_producer, int instance = primary) {
        start_recorder_with([&make_producer](pubsub_itc_fw::Reactor& /*reactor*/) { return std::move(make_producer); }, instance);
    }

    // Starts the arbiter and the primary, and then the secondary once the primary leads.
    void start_pair_led_by_primary() {
        start_arbiter();
        start_recorder(primary);
        ASSERT_TRUE(wait_for([this]() { return records_containing("this instance leads") == 1; }));
        start_recorder(secondary);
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

    static StoredTestMessage event_stored_before(int32_t trading_day, int64_t seq_no) {
        StoredTestMessage message;
        message.topic = "order_events";
        message.trading_day = trading_day;
        message.seq_no = seq_no;
        return message;
    }

    TestMessagingSystem system_;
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

TEST_F(RecorderIntegrationTest, OfTwoRecordersOnlyTheLeaderPublishes) {
    start_publisher(5000);
    start_pair_led_by_primary();
    ASSERT_TRUE(wait_until_all_stored());
    EXPECT_EQ(system_.given().size(), expected_.size());
    expect_every_event_once_repeats_are_discarded();
    // Longer than a lease lasts, so the leader has had to renew it.
    std::this_thread::sleep_for(std::chrono::seconds(2));
    EXPECT_EQ(system_.most_producers_at_once(), 1);
    EXPECT_EQ(records_containing("this instance leads"), 1U);
    EXPECT_EQ(records_containing("no longer leads"), 0U);
}

// Half of what the leader handed over is stored when it stops, and none of that was confirmed to it.
TEST_F(RecorderIntegrationTest, WhenTheLeaderStopsTheOtherPublishesWhatWasNotStored) {
    start_publisher(4000);
    system_.set_handling(Handling::StoreWithoutConfirming);
    system_.fail_message(2002);
    start_arbiter();
    // The primary does not try again before it is stopped.
    const std::chrono::milliseconds usual_delay = std::exchange(producer_.retry_delay, std::chrono::seconds(60));
    start_recorder(primary);
    ASSERT_TRUE(wait_for([this]() { return records_containing("The producer is replaced") == 1; }));
    producer_.retry_delay = usual_delay;
    start_recorder(secondary);
    const size_t stored_by_primary = system_.stored().size();
    ASSERT_EQ(system_.stored().back().seq_no, 2001);
    stop_recorder(primary);

    system_.set_handling(Handling::StoreAndConfirm);
    ASSERT_TRUE(wait_until_all_stored());
    EXPECT_EQ(records_containing("this instance leads"), 2U);
    // The publisher keeps one subscription for each name, so under one name each recorder would end the other's.
    EXPECT_GT(records_containing("'order_activity_recorder_1' asks for the topic execution_reports"), 0U);
    EXPECT_GT(records_containing("'order_activity_recorder_2' asks for the topic execution_reports"), 0U);
    EXPECT_EQ(system_.stored().size(), expected_.size()) << stored_by_primary << " events were stored by the first leader";
    expect_every_event_once_repeats_are_discarded();
    EXPECT_TRUE(wait_until_finished_with(4000));
    EXPECT_EQ(system_.most_producers_at_once(), 1);
}

// With no other recorder and no answer from the arbiter, the lease runs out. Nothing the recorder had handed over is stored after
// that, and it publishes all of it again when it is granted another.
TEST_F(RecorderIntegrationTest, ARecorderThatStopsLeadingPublishesNothingUntilItLeadsAgain) {
    start_publisher(2000);
    system_.set_handling(Handling::StoreNothing);
    start_arbiter();
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return system_.given().size() == expected_.size(); }));
    arbiter_->answering.store(false, std::memory_order_release);
    ASSERT_TRUE(wait_for([this]() { return records_containing("no longer leads") == 1; }));
    system_.set_handling(Handling::StoreAndConfirm);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(system_.producers(), 0);
    EXPECT_TRUE(system_.stored().empty());

    arbiter_->answering.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_until_all_stored());
    EXPECT_EQ(system_.given().size(), 2 * expected_.size());
    expect_every_event_once_repeats_are_discarded();
    EXPECT_TRUE(wait_until_finished_with(2000));
    EXPECT_EQ(records_containing("this instance leads"), 2U);
}

// The first event takes longer to hand over than the lease lasts, and the rest of its page is still to be handed over then. The other
// recorder may lead by that time, so none of it may be published.
TEST_F(RecorderIntegrationTest, NothingIsPublishedOnceTheLeaseHasRunOutAlthoughThatIsNotYetNoticed) {
    ProducerScript script;
    script.first_publish_takes = std::chrono::seconds(2);
    start_publisher(2000);
    start_arbiter();
    start_recorder([&script](external_messaging::ProducerReportSender sender) { return std::make_unique<ScriptedProducer>(script, sender); });
    ASSERT_TRUE(wait_for([&script]() { return script.positions_requested.load(std::memory_order_acquire) == 1; }));
    script.send(ProducerReport::Kind::NoEventStored, 2);
    ASSERT_TRUE(wait_for([&script]() { return script.published.load(std::memory_order_acquire) == 1; }));
    arbiter_->answering.store(false, std::memory_order_release);
    ASSERT_TRUE(wait_for([this]() { return records_containing("no longer leads") == 1; }));
    EXPECT_EQ(script.published.load(std::memory_order_acquire), 1);
    stop_recorder();
}

// It reports the fault once while it waits to be made the leader, once as the leader, and once more when it has stopped. It is not told
// its position while it leads, and does not look for one after that, so a position it does not know must not then count against it.
TEST_F(RecorderIntegrationTest, ARecorderThatCannotStoreEventsSaysSoAgainWheneverItsRoleChanges) {
    const std::string as_leader = "events have not been stored in the external messaging system";
    const std::string as_other = "It is not the leader, so events are still published by the recorder that is";
    start_publisher(1000);
    producer_.cannot_store_alarm_after = std::chrono::milliseconds(300);
    system_.disconnect();
    start_arbiter();
    start_recorder();
    ASSERT_TRUE(wait_for([&]() { return records_containing(as_leader) == 1; }));
    EXPECT_EQ(records_containing(as_other), 1U);
    arbiter_->answering.store(false, std::memory_order_release);
    ASSERT_TRUE(wait_for([&]() { return records_containing(as_other) == 2; }));
    system_.connect();
    EXPECT_TRUE(wait_for([this]() { return records_containing("is connected to the external messaging system again, and could take over") == 1; }));
    EXPECT_EQ(records_containing(as_leader), 1U);
}

TEST_F(RecorderIntegrationTest, EachRecorderReportsALostConnectionInTheWordsForItsRole) {
    const std::string as_leader = "events have not been stored in the external messaging system";
    const std::string as_other = "It is not the leader, so events are still published by the recorder that is";
    start_publisher(1000);
    producer_.cannot_store_alarm_after = std::chrono::milliseconds(300);
    start_pair_led_by_primary();
    ASSERT_TRUE(wait_until_all_stored());
    EXPECT_EQ(records_containing(as_leader) + records_containing(as_other), 0U);
    system_.disconnect();
    EXPECT_TRUE(wait_for([&]() { return records_containing(as_leader) == 1 && records_containing(as_other) == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    EXPECT_EQ(records_containing(as_leader), 1U);
    EXPECT_EQ(records_containing(as_other), 1U);

    system_.connect();
    EXPECT_TRUE(wait_for([this]() { return records_containing("events can be stored in the external messaging system again") == 1; }));
    EXPECT_TRUE(wait_for([this]() { return records_containing("is connected to the external messaging system again, and could take over") == 1; }));
    EXPECT_EQ(records_containing("this instance leads"), 1U) << "losing the external messaging system changed which recorder leads";
}

// At the end of the day the leader goes on until every event of the day is stored, and then stops of its own accord (R-0222).
TEST_F(RecorderIntegrationTest, AtTheEndOfTheDayTheRecorderStopsOnceEveryEventIsStored) {
    start_publisher_of_a_day_that_ends(3000);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return recorder_stopped(); }));
    EXPECT_EQ(system_.stored().size(), expected_.size()) << "it stopped before every event was stored";
    expect_every_event_once_repeats_are_discarded();
    EXPECT_TRUE(wait_until_finished_with(3000)) << "the publisher was not told, before the recorder stopped, that the day's last report is finished with";
    EXPECT_EQ(records_containing("shutdown entered. Reason: every event of trading day 20261215 is stored, up to the day's last execution report, "
                                 "record 3000"),
              1U);
    EXPECT_EQ(records_containing("is incomplete"), 0U);
}

// With nothing being stored, the leader waits only for end_of_day_wait, reports the day incomplete at Critical once, and stops.
TEST_F(RecorderIntegrationTest, AtTheEndOfTheDayWithEventsNotStoredItReportsTheDayIncompleteAndStops) {
    end_of_day_wait_ = std::chrono::milliseconds(500);
    system_.disconnect();
    start_publisher_of_a_day_that_ends(1000);
    const auto started = std::chrono::steady_clock::now();
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return recorder_stopped(); }));
    EXPECT_GE(std::chrono::steady_clock::now() - started, end_of_day_wait_) << "it stopped before end_of_day_wait had passed";
    EXPECT_EQ(records_containing("the external record of trading day 20261215 is incomplete"), 1U) << "said once, at Critical";
    EXPECT_EQ(records_containing("the day's last execution report is record 1000. The day's archived WALs must be kept"), 1U);
    EXPECT_EQ(records_containing("shutdown entered. Reason: the end-of-day end of trading day 20261215, with the day's external record incomplete"), 1U);
}

// Of two recorders, the one that does not lead stops as soon as the day ends, and the leader once every event is stored.
TEST_F(RecorderIntegrationTest, AtTheEndOfTheDayTheOtherStopsAtOnceAndTheLeaderFinishesTheDay) {
    start_publisher(3000);
    start_pair_led_by_primary();
    ASSERT_TRUE(wait_for([this]() { return records_containing("the other recorder leads, so this instance publishes nothing") == 1; }));
    end_the_day_now();
    ASSERT_TRUE(wait_for([this]() { return recorder_stopped(primary) && recorder_stopped(secondary); }));
    EXPECT_EQ(system_.stored().size(), expected_.size());
    expect_every_event_once_repeats_are_discarded();
    EXPECT_EQ(records_containing("shutdown entered. Reason: the end-of-day end, at record 3002; this instance does not lead"), 1U);
    EXPECT_EQ(records_containing("shutdown entered. Reason: every event of trading day 20261215 is stored, up to the day's last execution "
                                 "report, record 3000"),
              1U);
    EXPECT_EQ(records_containing("is incomplete"), 0U);
}

// The end of the day arrives before the arbiter has given either instance the lead. With no arbiter running after the end of the day
// its role could never be decided, so it stops at once, and publishes nothing.
TEST_F(RecorderIntegrationTest, AnInstanceThatDoesNotYetLeadWhenTheDayEndsStopsAtOnce) {
    start_publisher_of_a_day_that_ends(1000);
    start_arbiter();
    start_recorder(primary);
    ASSERT_TRUE(wait_for([this]() { return recorder_stopped(primary); }));
    EXPECT_EQ(records_containing("shutdown entered. Reason: the end-of-day end, at record 1002; this instance does not lead"), 1U);
    EXPECT_EQ(records_containing("this instance leads"), 0U);
    EXPECT_TRUE(system_.given().empty());
}

// The arbiters stop when the day ends, so the leader's lease runs out while it waits for the last events to be stored. It must go on
// leading, and finish the day, rather than stop as an instance that does not lead.
TEST_F(RecorderIntegrationTest, TheLeaderFinishesTheDayAfterItsLeaseHasRunOut) {
    // Nothing can be stored, so the leader is still waiting for the day's events to be stored when its lease runs out.
    system_.disconnect();
    start_publisher(2000);
    start_pair_led_by_primary();
    ASSERT_TRUE(wait_for([this]() { return records_containing("the other recorder leads, so this instance publishes nothing") == 1; }));
    end_the_day_now();
    ASSERT_TRUE(wait_for([this]() { return recorder_stopped(secondary); }));
    arbiter_->answering.store(false, std::memory_order_release);
    // Longer than a lease lasts.
    std::this_thread::sleep_for(std::chrono::seconds(2));
    EXPECT_FALSE(recorder_stopped(primary)) << "the leader stopped once its lease ran out";
    EXPECT_EQ(records_containing("lease has run out, as it must once the day has ended"), 1U);
    system_.connect();
    ASSERT_TRUE(wait_for([this]() { return recorder_stopped(primary); }));
    EXPECT_EQ(system_.stored().size(), expected_.size());
    expect_every_event_once_repeats_are_discarded();
    EXPECT_EQ(records_containing("shutdown entered. Reason: every event of trading day 20261215 is stored, up to the day's last execution "
                                 "report, record 2000"),
              1U);
    EXPECT_EQ(records_containing("is incomplete"), 0U);
    EXPECT_EQ(records_containing("no longer leads"), 0U);
}

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <external_messaging/ProducerConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/WalWriter.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/TestEventListenerThread.hpp>

#include <order_activity_recorder_test_events.hpp>
#include <test_events.hpp>

#include "ArbiterStandInThread.hpp"
#include "DayOfRecords.hpp"
#include "OrderActivityRecorderConfiguration.hpp"
#include "PublisherThread.hpp"
#include "RecorderThread.hpp"

namespace order_activity_recorder {

/// A recorder's thread and a publisher for it to read from, each in a reactor of its own and connected over TCP. With start_arbiter(),
/// high availability is on, and there can be a second recorder.
class RecorderWithPublisherTest : public ::testing::Test {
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
        start_test_event_listener();
    }

    void TearDown() override {
        stop_recorder(primary);
        stop_recorder(secondary);
        stop(listener_reactor_, listener_runner_);
        listener_.reset();
        stop(arbiter_reactor_, arbiter_runner_);
        arbiter_.reset();
        stop(publisher_reactor_, publisher_runner_);
        publisher_.reset();
        writer_.reset();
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
        write_day(last, unreadable, DayEnds::No);
        start_publisher_of_what_is_written();
    }

    // Writes records 1 to `last`, then the end-of-day begin, naming the latest execution report among them, and the end-of-day end;
    // and starts the publisher.
    void start_publisher_of_a_day_that_ends(int64_t last) {
        write_day(last, 0, DayEnds::Yes);
        start_publisher_of_what_is_written();
    }

    // Appends the end-of-day begin, naming the latest execution report written, and the end-of-day end, to the WAL the publisher is
    // serving, and has the publisher serve them.
    void end_the_day_now() {
        const int64_t last = last_written_;
        const std::vector<uint8_t> begin =
            DayOfRecords::phase_entry(last + 1, pubsub_itc_fw_app::TradingPhase::EndOfDayBegin, DayOfRecords::last_execution_report_up_to(last));
        writer_->append(last + 1, begin.data(), begin.size());
        const std::vector<uint8_t> end = DayOfRecords::phase_entry(last + 2, pubsub_itc_fw_app::TradingPhase::EndOfDayEnd, 0);
        writer_->append(last + 2, end.data(), end.size());
        last_written_ = last + 2;
        publisher_->technical_events_appended_through.store(last + 2, std::memory_order_release);
    }

    // Whether the recorder has stopped of its own accord, or is stopping.
    bool recorder_stopped(int instance = primary) const {
        const RunningRecorder& recorder = recorders_.at(static_cast<size_t>(instance) - 1);
        return recorder.reactor != nullptr && recorder.reactor->is_finished();
    }

  private:
    enum class DayEnds { No, Yes };

    void write_day(int64_t last, int64_t unreadable, DayEnds ends) {
        writer_ = std::make_unique<pubsub_itc_fw::WalWriter>();
        pubsub_itc_fw::WalWriter& writer = *writer_;
        writer.open(wal_directory_, 16UL * 1024UL * 1024UL, {0, 0});
        last_written_ = last;
        for (int64_t seq_no = 1; seq_no <= last; ++seq_no) {
            const std::vector<uint8_t> entry = seq_no == unreadable ? DayOfRecords::unreadable_entry(seq_no) : DayOfRecords::entry_for(seq_no);
            writer.append(seq_no, entry.data(), entry.size());
            if (seq_no != unreadable && DayOfRecords::has_event(seq_no)) {
                expected_.push_back(seq_no);
            }
        }
        if (ends == DayEnds::Yes) {
            const std::vector<uint8_t> begin =
                DayOfRecords::phase_entry(last + 1, pubsub_itc_fw_app::TradingPhase::EndOfDayBegin, DayOfRecords::last_execution_report_up_to(last));
            writer.append(last + 1, begin.data(), begin.size());
            const std::vector<uint8_t> end = DayOfRecords::phase_entry(last + 2, pubsub_itc_fw_app::TradingPhase::EndOfDayEnd, 0);
            writer.append(last + 2, end.data(), end.size());
            last_written_ = last + 2;
        }
    }

    // The WAL the publisher serves, kept open so that a test can end the day while everything runs, and the last record in it.
    std::unique_ptr<pubsub_itc_fw::WalWriter> writer_;
    int64_t last_written_{0};

    void start_publisher_of_what_is_written() {
        publisher_reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration(), publisher_services_, logger_->logger);
        publisher_reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{"127.0.0.1", 0}, pubsub_itc_fw::ThreadID{2});
        publisher_ = pubsub_itc_fw::ApplicationThread::create<PublisherThread>(logger_->logger, *publisher_reactor_, wal_directory_);
        publisher_reactor_->register_thread(publisher_);
        publisher_runner_ = run(*publisher_reactor_);
        ASSERT_TRUE(wait_for([this]() { return publisher_reactor_->is_initialized(); }));
    }

  protected:
    // Turns high availability on, for the recorders started after this. It grants nothing for the first lease period.
    void start_arbiter() {
        lease_.period = std::chrono::milliseconds(1000);
        lease_.drift_allowance = std::chrono::milliseconds(200);
        lease_.renewal_interval = std::chrono::milliseconds(300);
        arbiter_reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration(), publisher_services_, logger_->logger);
        arbiter_reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{"127.0.0.1", 0}, pubsub_itc_fw::ThreadID{2});
        arbiter_ = pubsub_itc_fw::ApplicationThread::create<ArbiterStandInThread>(logger_->logger, *arbiter_reactor_, lease_.period);
        arbiter_reactor_->register_thread(arbiter_);
        arbiter_runner_ = run(*arbiter_reactor_);
        ASSERT_TRUE(wait_for([this]() { return arbiter_reactor_->is_initialized(); }));
    }

    // Given the reactor before it runs, says how the recorder is to make its producer.
    using ProducerChooser = std::function<RecorderThread::ProducerMaker(pubsub_itc_fw::Reactor& reactor)>;

    static constexpr int primary = 1;
    static constexpr int secondary = 2;

    void start_recorder_with(const ProducerChooser& choose_producer, int instance = primary) {
        RunningRecorder& recorder = recorders_.at(static_cast<size_t>(instance) - 1);
        const uint16_t port = publisher_reactor_->get_inbound_listener_port(0);
        OrderActivityRecorderConfiguration config;
        config.publisher_primary_host = "127.0.0.1";
        config.publisher_primary_port = port;
        config.technical_events.primary_host = "127.0.0.1";
        config.technical_events.primary_port = port;
        config.external_messaging.producer = producer_;
        config.end_of_day_wait = end_of_day_wait_;
        config.replay = replay_;
        config.instance_id = instance;
        config.test_events.enabled = true;
        config.test_events.host = "127.0.0.1";
        config.test_events.port = listener_reactor_->get_inbound_listener_port(0);
        config.test_events.component = std::string(recorder_component);
        recorder.services = std::make_unique<pubsub_itc_fw::ServiceRegistry>();
        add_service(recorder, RecorderThread::publisher_primary_service, port);
        add_service(recorder, std::string(pubsub_itc_fw::TestEventChannel::service_name).c_str(), config.test_events.port);
        ASSERT_EQ(config.technical_events.register_publishers(*recorder.services).size(), 1U);
        if (arbiter_ != nullptr) {
            config.ha_enabled = true;
            config.lease = lease_;
            const RunningRecorder& other = recorders_.at(static_cast<size_t>(instance == primary ? secondary : primary) - 1);
            add_service(recorder, RecorderThread::publisher_secondary_service, port_nothing_listens_on);
            // One connection between the two recorders is enough, so only the one started second needs to know where the other is.
            add_service(recorder, RecorderThread::peer_service,
                        other.reactor == nullptr ? port_nothing_listens_on : other.reactor->get_inbound_listener_port(0));
            add_service(recorder, RecorderThread::arbiter_primary_service, arbiter_reactor_->get_inbound_listener_port(0));
            add_service(recorder, RecorderThread::arbiter_secondary_service, port_nothing_listens_on);
        }
        recorder.reactor = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration(), *recorder.services, logger_->logger);
        if (config.ha_enabled) {
            recorder.reactor->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{"127.0.0.1", config.peer_listen_port},
                                                        pubsub_itc_fw::ThreadID{1});
        }
        recorder.thread =
            pubsub_itc_fw::ApplicationThread::create<RecorderThread>(logger_->logger, *recorder.reactor, config, choose_producer(*recorder.reactor));
        recorder.reactor->register_thread(recorder.thread);
        recorder.runner = run(*recorder.reactor);
        ASSERT_TRUE(wait_for([&recorder]() { return recorder.reactor->is_initialized(); }));
    }

    void stop_recorder(int instance = primary) {
        RunningRecorder& recorder = recorders_.at(static_cast<size_t>(instance) - 1);
        stop(recorder.reactor, recorder.runner);
        recorder.thread.reset();
    }

    bool wait_until_finished_with(int64_t seq_no) const {
        return wait_for([this, seq_no]() { return publisher_->recorder_finished_with.load(std::memory_order_acquire) == seq_no; });
    }

    // The name every recorder gives itself in its test events. The two recorders are told apart by their instance ids, primary and secondary.
    static constexpr std::string_view recorder_component{"order_activity_recorder"};

    // Every test event of type Message that a recorder has sent, decoded, in the order they arrived; from either recorder when instance is 0.
    template <typename Message, typename View> std::vector<View> recorder_events(int instance = 0) const {
        return listener_->events<Message, View>(recorder_component, instance);
    }

    // How many test events of type Message a recorder has sent, or either when instance is 0, for which `counted` is true.
    template <typename Message, typename View> size_t count_recorder_events(const std::function<bool(const View&)>& counted, int instance = 0) const {
        size_t count = 0;
        for (const View& event : recorder_events<Message, View>(instance)) {
            count += counted(event) ? 1U : 0U;
        }
        return count;
    }

    // How many times a recorder, or either when instance is 0, told a person that it cannot store events (able false), or that it can
    // again (able true).
    size_t storing_changes(bool able, int instance = 0) const {
        return count_recorder_events<pubsub_itc_fw_app::StoringChanged, pubsub_itc_fw_app::StoringChangedView>(
            [able](const pubsub_itc_fw_app::StoringChangedView& change) { return change.able == able; }, instance);
    }

    enum class Role { Leading, NotLeading };

    // How many times a recorder, or either when instance is 0, told a person, while it had the role given, that it cannot store events.
    size_t cannot_store_said(Role role, int instance = 0) const {
        return storing_said(false, role, instance);
    }

    // How many times a recorder, or either when instance is 0, told a person, while it had the role given, that it can store events again.
    size_t can_store_again_said(Role role, int instance = 0) const {
        return storing_said(true, role, instance);
    }

    size_t storing_said(bool able, Role role, int instance) const {
        return count_recorder_events<pubsub_itc_fw_app::StoringChanged, pubsub_itc_fw_app::StoringChangedView>(
            [able, role](const pubsub_itc_fw_app::StoringChangedView& change) { return change.able == able && change.leading == (role == Role::Leading); },
            instance);
    }

    // How many times the producer of a recorder, or of either when instance is 0, connected to the external messaging system (connected
    // true) or lost its connection (connected false).
    size_t external_connection_changes(bool connected, int instance = 0) const {
        return count_recorder_events<pubsub_itc_fw_app::ExternalConnectionChanged, pubsub_itc_fw_app::ExternalConnectionChangedView>(
            [connected](const pubsub_itc_fw_app::ExternalConnectionChangedView& change) { return change.connected == connected; }, instance);
    }

    // How many times a recorder, or either when instance is 0, was told this of the last event stored.
    size_t last_stored_event_found(pubsub_itc_fw_app::LastStoredEvent found, int instance = 0) const {
        return count_recorder_events<pubsub_itc_fw_app::LastStoredEventFound, pubsub_itc_fw_app::LastStoredEventFoundView>(
            [found](const pubsub_itc_fw_app::LastStoredEventFoundView& event) { return event.found == found; }, instance);
    }

    // How many times a recorder, or either when instance is 0, replaced its producer for the reason given, or for any reason when `because`
    // is empty.
    size_t producers_replaced(std::optional<pubsub_itc_fw_app::ProducerReplacedBecause> because = std::nullopt, int instance = 0) const {
        return count_recorder_events<pubsub_itc_fw_app::ProducerReplaced, pubsub_itc_fw_app::ProducerReplacedView>(
            [because](const pubsub_itc_fw_app::ProducerReplacedView& replaced) { return !because.has_value() || replaced.because == *because; }, instance);
    }

    // How many times a recorder, or either when instance is 0, stopped reading from the publisher.
    size_t times_reading_stopped(int instance = 0) const {
        return count_recorder_events<pubsub_itc_fw_app::ReadingChanged, pubsub_itc_fw_app::ReadingChangedView>(
            [](const pubsub_itc_fw_app::ReadingChangedView& change) { return !change.reading; }, instance);
    }

    // How many times a recorder, or either when instance is 0, has begun to lead.
    size_t times_began_to_lead(int instance = 0) const {
        return role_changes(instance, [](const pubsub_itc_fw::RoleChangedView& change) {
            return change.to_role == pubsub_itc_fw::LeadershipRole::Leader && change.from_role != pubsub_itc_fw::LeadershipRole::Leader;
        });
    }

    // How many times a recorder, or either when instance is 0, has stopped leading.
    size_t times_stopped_leading(int instance = 0) const {
        return role_changes(instance, [](const pubsub_itc_fw::RoleChangedView& change) {
            return change.from_role == pubsub_itc_fw::LeadershipRole::Leader && change.to_role != pubsub_itc_fw::LeadershipRole::Leader;
        });
    }

    // How many times a recorder that was not leading, or either when instance is 0, has learnt that the other one leads.
    size_t times_learnt_the_other_leads(int instance = 0) const {
        return role_changes(instance, [](const pubsub_itc_fw::RoleChangedView& change) {
            return change.to_role == pubsub_itc_fw::LeadershipRole::Follower && change.from_role != pubsub_itc_fw::LeadershipRole::Leader;
        });
    }

    // The one RecorderStoppedForTheEndOfDay a recorder sent, once it has sent it.
    std::optional<pubsub_itc_fw_app::RecorderStoppedForTheEndOfDayView> stopped_for_the_end_of_day(int instance) const {
        const auto stopped = recorder_events<pubsub_itc_fw_app::RecorderStoppedForTheEndOfDay, pubsub_itc_fw_app::RecorderStoppedForTheEndOfDayView>(instance);
        EXPECT_LE(stopped.size(), 1U) << "recorder " << instance << " said more than once that it stopped for the end of the day";
        return stopped.empty() ? std::nullopt : std::optional(stopped.front());
    }

    // Counts the Quill log records that contain `text`. Used only for what the log tells a person, which is the log's own business: a
    // test of what the recorder did decides from its test events.
    size_t records_containing(const std::string& text) const {
        size_t count = 0;
        for (const std::string& record : logger_->records()) {
            count += record.find(text) != std::string::npos ? 1U : 0U;
        }
        return count;
    }

    std::unique_ptr<pubsub_itc_fw::tests_common::LoggerWithSink> logger_;
    std::string wal_directory_;
    external_messaging::ProducerConfiguration producer_;
    // How long a recorder started after this is set goes on after the end-of-day end.
    std::chrono::milliseconds end_of_day_wait_{std::chrono::seconds(30)};
    // Whether the recorder is started as for --replay, publishing a day that has ended again.
    bool replay_{false};
    // The records there should be an event for, in order.
    std::vector<int64_t> expected_;
    std::shared_ptr<PublisherThread> publisher_;
    std::shared_ptr<ArbiterStandInThread> arbiter_;
    std::shared_ptr<pubsub_itc_fw::tests_common::TestEventListenerThread> listener_;

  private:
    // Only a program with special permission can listen on a port this low.
    static constexpr uint16_t port_nothing_listens_on = 1;

    struct RunningRecorder {
        std::unique_ptr<pubsub_itc_fw::ServiceRegistry> services;
        std::unique_ptr<pubsub_itc_fw::Reactor> reactor;
        std::shared_ptr<RecorderThread> thread;
        std::unique_ptr<pubsub_itc_fw::ThreadWithJoinTimeout> runner;
    };

    static void add_service(const RunningRecorder& recorder, const char* name, uint16_t port) {
        recorder.services->add(name, pubsub_itc_fw::NetworkEndpointConfiguration{"127.0.0.1", port}, pubsub_itc_fw::NetworkEndpointConfiguration{});
    }

    void start_test_event_listener() {
        listener_reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration(), publisher_services_, logger_->logger);
        listener_reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{"127.0.0.1", 0}, pubsub_itc_fw::ThreadID{2});
        listener_ = pubsub_itc_fw::ApplicationThread::create<pubsub_itc_fw::tests_common::TestEventListenerThread>(logger_->logger, *listener_reactor_);
        listener_reactor_->register_thread(listener_);
        listener_runner_ = run(*listener_reactor_);
        ASSERT_TRUE(wait_for([this]() { return listener_reactor_->is_initialized(); }));
    }

    size_t role_changes(int instance, const std::function<bool(const pubsub_itc_fw::RoleChangedView&)>& counted) const {
        size_t count = 0;
        for (const pubsub_itc_fw::RoleChangedView& change : recorder_events<pubsub_itc_fw::RoleChanged, pubsub_itc_fw::RoleChangedView>(instance)) {
            count += counted(change) ? 1U : 0U;
        }
        return count;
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
    pubsub_itc_fw::LeaseTiming lease_;
    std::unique_ptr<pubsub_itc_fw::Reactor> arbiter_reactor_;
    std::unique_ptr<pubsub_itc_fw::ThreadWithJoinTimeout> arbiter_runner_;
    std::unique_ptr<pubsub_itc_fw::Reactor> listener_reactor_;
    std::unique_ptr<pubsub_itc_fw::ThreadWithJoinTimeout> listener_runner_;
    // The primary, then the secondary.
    std::array<RunningRecorder, 2> recorders_;
};

} // namespaces

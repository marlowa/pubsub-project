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
#include <string>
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
    }

    void TearDown() override {
        stop_recorder(primary);
        stop_recorder(secondary);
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
        config.instance_id = instance;
        recorder.services = std::make_unique<pubsub_itc_fw::ServiceRegistry>();
        add_service(recorder, RecorderThread::publisher_primary_service, port);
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
    // The records there should be an event for, in order.
    std::vector<int64_t> expected_;
    std::shared_ptr<PublisherThread> publisher_;
    std::shared_ptr<ArbiterStandInThread> arbiter_;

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
    // The primary, then the secondary.
    std::array<RunningRecorder, 2> recorders_;
};

} // namespaces

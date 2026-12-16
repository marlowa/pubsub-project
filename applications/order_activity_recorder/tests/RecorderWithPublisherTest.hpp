#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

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
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/WalWriter.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

#include "DayOfRecords.hpp"
#include "OrderActivityRecorderConfiguration.hpp"
#include "PublisherThread.hpp"
#include "RecorderThread.hpp"

namespace order_activity_recorder {

/// A recorder's thread and a publisher for it to read from, each in a reactor of its own and connected over TCP.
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
                const std::vector<uint8_t> entry = seq_no == unreadable ? DayOfRecords::unreadable_entry(seq_no) : DayOfRecords::entry_for(seq_no);
                writer.append(seq_no, entry.data(), entry.size());
                if (seq_no != unreadable && DayOfRecords::has_event(seq_no)) {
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

    // Given the reactor before it runs, says how the recorder is to make its producer.
    using ProducerChooser = std::function<RecorderThread::ProducerMaker(pubsub_itc_fw::Reactor& reactor)>;

    void start_recorder_with(const ProducerChooser& choose_producer) {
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
        recorder_ = pubsub_itc_fw::ApplicationThread::create<RecorderThread>(logger_->logger, *recorder_reactor_, config, choose_producer(*recorder_reactor_));
        recorder_reactor_->register_thread(recorder_);
        recorder_runner_ = run(*recorder_reactor_);
    }

    void stop_recorder() {
        stop(recorder_reactor_, recorder_runner_);
        recorder_.reset();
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
    // The records there should be an event for, in order.
    std::vector<int64_t> expected_;
    std::shared_ptr<PublisherThread> publisher_;

  private:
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

} // namespaces

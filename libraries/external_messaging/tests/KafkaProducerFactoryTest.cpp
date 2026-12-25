// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file KafkaProducerFactoryTest.cpp
 * @brief Tests that the factory makes the Kafka producer, and the thread that collects its reports, when the configuration chooses
 *        Kafka. Nothing here connects to anything: a producer connects only when it is started, which KafkaProducerTest.cpp tests.
 */

#include <chrono>
#include <memory>
#include <thread>

#include <gtest/gtest.h>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingProducerInterface.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/KafkaAuthentication.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/KafkaProducer.hpp>
#include <external_messaging/ProducerConfiguration.hpp>
#include <external_messaging/ProducerFactory.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>

namespace external_messaging::tests {

namespace {

const pubsub_itc_fw::ThreadID publishing_thread_id{1};
const pubsub_itc_fw::ThreadID report_thread_id{2};

pubsub_itc_fw::ReactorConfiguration make_reactor_configuration() {
    pubsub_itc_fw::ReactorConfiguration configuration{};
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
    configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
    configuration.metrics_configuration.enabled = false;
    return configuration;
}

ExternalMessagingConfiguration make_configuration() {
    ExternalMessagingConfiguration configuration;
    configuration.system = ExternalMessagingSystem::Kafka;
    ProducerConfiguration producer;
    producer.producer_identity = "oar";
    configuration.producer = producer;
    KafkaConnectionConfiguration connection;
    connection.bootstrap_servers = {"first:9093"};
    connection.trusted_certificates_file = "authority.pem";
    connection.authentication = KafkaAuthentication::ScramSha512;
    connection.username = "recorder";
    connection.password = "a password";
    configuration.kafka = connection;
    return configuration;
}

} // un-named namespace

TEST(KafkaProducerFactoryTest, KafkaGivesTheKafkaProducerAndAThreadToCollectItsReports) {
    pubsub_itc_fw::tests_common::LoggerWithSink logger{pubsub_itc_fw::FwLogLevel::Info};
    const pubsub_itc_fw::ServiceRegistry services;
    pubsub_itc_fw::Reactor reactor{make_reactor_configuration(), services, logger.logger};
    const ProducerFactory factory(logger.logger, reactor, make_configuration(), report_thread_id);

    // The factory has registered the thread that collects reports, so the reactor runs it.
    pubsub_itc_fw::ThreadWithJoinTimeout runner([&reactor]() { reactor.run(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!reactor.is_initialized() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(reactor.is_initialized());
    EXPECT_TRUE(logger.contains_message("Registered application thread: KafkaReportThread"));

    std::unique_ptr<ExternalMessagingProducerInterface> producer = factory.make(ProducerReportSender(reactor, publishing_thread_id));
    EXPECT_NE(dynamic_cast<KafkaProducer*>(producer.get()), nullptr);
    producer.reset();
    reactor.shutdown("test complete");
    EXPECT_TRUE(runner.join_with_timeout(std::chrono::seconds(10)));
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file ProducerFactoryTest.cpp
 * @brief Tests that the factory makes the producer of the external messaging system the configuration chooses, for the system for
 *        tests. KafkaProducerFactoryTest.cpp tests it for Kafka.
 */

#include <chrono>
#include <memory>

#include <gtest/gtest.h>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingProducerInterface.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/ProducerConfiguration.hpp>
#include <external_messaging/ProducerFactory.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/TestProducer.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>

namespace external_messaging::tests {

namespace {

const pubsub_itc_fw::ThreadID publishing_thread_id{1};
const pubsub_itc_fw::ThreadID helper_thread_id{2};

pubsub_itc_fw::ReactorConfiguration make_reactor_configuration() {
    pubsub_itc_fw::ReactorConfiguration configuration{};
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
    configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
    configuration.metrics_configuration.enabled = false;
    return configuration;
}

ExternalMessagingConfiguration make_configuration(ExternalMessagingSystem system) {
    ExternalMessagingConfiguration configuration;
    configuration.system = system;
    ProducerConfiguration producer;
    producer.producer_identity = "oar";
    configuration.producer = producer;
    return configuration;
}

} // un-named namespace

class ProducerFactoryTest : public ::testing::Test {
  protected:
    pubsub_itc_fw::tests_common::LoggerWithSink logger_{pubsub_itc_fw::FwLogLevel::Info};
    const pubsub_itc_fw::ServiceRegistry services_;
    pubsub_itc_fw::Reactor reactor_{make_reactor_configuration(), services_, logger_.logger};
};

TEST_F(ProducerFactoryTest, TheTestSystemGivesTheTestProducerAndWarnsThatNothingLeavesTheProcess) {
    const ProducerFactory factory(logger_.logger, reactor_, make_configuration(ExternalMessagingSystem::Test), helper_thread_id);
    const std::unique_ptr<ExternalMessagingProducerInterface> producer = factory.make(ProducerReportSender(reactor_, publishing_thread_id));
    EXPECT_NE(dynamic_cast<TestProducer*>(producer.get()), nullptr);
    EXPECT_TRUE(logger_.contains_message("reach nobody"));
}

} // namespaces

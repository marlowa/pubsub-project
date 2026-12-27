// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <unistd.h>

#include <array>
#include <memory>
#include <string>

#include <fmt/format.h>

#include <external_messaging/ProducerFactory.hpp>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/TestMessagingSystem.hpp>
#include <external_messaging/TestProducer.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

#ifdef EXTERNAL_MESSAGING_HAS_KAFKA
#include <external_messaging/KafkaProducer.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/KafkaReportThread.hpp>
#endif

namespace external_messaging {

namespace {

#ifdef EXTERNAL_MESSAGING_HAS_KAFKA
// Tells the administrator of Kafka which process on which machine a connection is from. The producer identity alone does not, because
// it is the same in both instances of a program.
std::string make_client_id(const std::string& producer_identity) {
    std::array<char, 256> host{};
    if (::gethostname(host.data(), host.size() - 1) != 0) {
        host[0] = '\0';
    }
    return fmt::format("{}-{}-{}", producer_identity, host.data(), ::getpid());
}
#endif

} // un-named namespace

ProducerFactory::ProducerFactory(pubsub_itc_fw::QuillLogger& logger, [[maybe_unused]] pubsub_itc_fw::Reactor& reactor,
                                 const ExternalMessagingConfiguration& configuration, [[maybe_unused]] pubsub_itc_fw::ThreadID helper_thread) {
    const std::string identity = pubsub_itc_fw::required_value(configuration.producer, "ProducerFactory: the producer settings").producer_identity;
    switch (configuration.system) {
        case ExternalMessagingSystem::Test: {
            PUBSUB_LOG_STR(logger, pubsub_itc_fw::FwLogLevel::Warning,
                           "the external messaging system is the one for tests -- events are kept in this process's memory and reach nobody");
            auto system = std::make_shared<TestMessagingSystem>();
            make_ = [system, identity](ProducerReportSender sender) { return std::make_unique<TestProducer>(*system, sender, identity); };
            return;
        }
        case ExternalMessagingSystem::Kafka: {
#ifdef EXTERNAL_MESSAGING_HAS_KAFKA
            const KafkaConnectionConfiguration connection = pubsub_itc_fw::required_value(configuration.kafka, "ProducerFactory: the Kafka settings");
            const std::string client_id = make_client_id(identity);
            const KafkaProperties producer_properties = make_producer_properties(connection, client_id);
            const KafkaProperties watching_properties = make_watching_properties(connection, client_id);
            const std::shared_ptr<KafkaReportThread> thread =
                KafkaReportThread::add_to(logger, reactor, helper_thread, make_reader_properties(connection, client_id));
            make_ = [connection, producer_properties, watching_properties, thread, identity](ProducerReportSender sender) {
                return std::make_unique<KafkaProducer>(connection, producer_properties, watching_properties, thread, sender, identity);
            };
            return;
#else
            break;
#endif
        }
    }
    // The configuration loader refuses a system this build does not have.
    throw pubsub_itc_fw::ConfigurationException(fmt::format("this build cannot publish to {}", to_string(configuration.system)));
}

} // namespaces

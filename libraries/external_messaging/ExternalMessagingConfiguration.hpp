#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <optional>
#include <string>
#include <vector>

#include <external_messaging/ConsumerConfiguration.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/ProducerConfiguration.hpp>

namespace external_messaging {

/// A program's [external_messaging] section, read and checked by ExternalMessagingConfigurationLoader.
struct ExternalMessagingConfiguration {
    ExternalMessagingSystem system{ExternalMessagingSystem::Test};
    /// Present if the program publishes.
    std::optional<ProducerConfiguration> producer;
    /// Present if the program consumes.
    std::optional<ConsumerConfiguration> consumer;
    /// Present if the system is Kafka.
    std::optional<KafkaConnectionConfiguration> kafka;

    /**
     * @brief Every setting in use, one to a line, for the program to log when it starts. A password is shown as asterisks.
     */
    [[nodiscard]] std::vector<std::string> describe() const;
};

} // namespaces

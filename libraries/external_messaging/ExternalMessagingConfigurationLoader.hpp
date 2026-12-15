#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <vector>

#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/ProgramTopic.hpp>

namespace external_messaging {

/**
 * @brief Reads the [external_messaging] section of a program's configuration (docs/pubsub/oar_external_stream.md, section 10).
 *
 * Everything that can be checked without the network is checked here, and every problem found is reported together: a
 * missing or mistyped key, a key that nothing reads, a value that makes no sense, a file or password that is not there, and
 * topics or schemas that are not those the program was built for.
 */
class ExternalMessagingConfigurationLoader {
  public:
    /// The most unconfirmed events that librdkafka is allowed to hold. The high watermark has to be below it.
    static constexpr int64_t kafka_unconfirmed_limit = 100'000;

    /// The systems this build of the library can use.
    [[nodiscard]] static std::vector<ExternalMessagingSystem> systems_built();

    /**
     * @param[in] toml      The program's whole configuration.
     * @param[in] produces  Every topic the program's code publishes to. Empty if it does not publish.
     * @param[in] consumes  Every topic the program's code can consume from. Empty if it does not consume.
     * @param[in] available The systems that may be chosen, which are those of systems_built() except in tests.
     * @return The configuration. Throws ConfigurationException, naming every problem, if there is any.
     */
    [[nodiscard]] static ExternalMessagingConfiguration load(const pubsub_itc_fw::TomlConfiguration& toml, const std::vector<ProgramTopic>& produces,
                                                             const std::vector<ProgramTopic>& consumes,
                                                             const std::vector<ExternalMessagingSystem>& available = systems_built());
};

} // namespaces

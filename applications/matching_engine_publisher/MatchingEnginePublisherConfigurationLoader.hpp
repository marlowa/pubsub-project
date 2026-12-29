#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>

#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include "MatchingEnginePublisherConfiguration.hpp"

namespace matching_engine_publisher {

/**
 * @brief Loads MatchingEnginePublisherConfiguration from a TOML file.
 *
 * Throws pubsub_itc_fw::ConfigurationException on any error.
 */
class MatchingEnginePublisherConfigurationLoader {
  public:
    static MatchingEnginePublisherConfiguration load(const std::string& file_path);

    /** @brief As above, from a configuration already read, so that a test can give one without a file. */
    static MatchingEnginePublisherConfiguration load(const pubsub_itc_fw::TomlConfiguration& toml);
};

} // namespaces

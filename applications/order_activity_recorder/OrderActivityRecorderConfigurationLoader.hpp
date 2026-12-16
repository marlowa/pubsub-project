#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <vector>

#include <external_messaging/ProgramTopic.hpp>

#include "OrderActivityRecorderConfiguration.hpp"

namespace order_activity_recorder {

/// Reads and checks the order activity recorder's configuration file.
class OrderActivityRecorderConfigurationLoader {
  public:
    /// The topics the recorder publishes to, with the schema of the events on each.
    [[nodiscard]] static std::vector<external_messaging::ProgramTopic> published_topics();

    /**
     * @param[in] file_path The configuration file.
     * @return The configuration. Throws ConfigurationException, saying what is wrong, if it cannot be used.
     */
    [[nodiscard]] static OrderActivityRecorderConfiguration load(const std::string& file_path);
};

} // namespaces

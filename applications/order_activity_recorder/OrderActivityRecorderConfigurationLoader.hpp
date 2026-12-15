#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>

#include "OrderActivityRecorderConfiguration.hpp"

namespace order_activity_recorder {

/// Reads and checks the order activity recorder's configuration file.
class OrderActivityRecorderConfigurationLoader {
  public:
    /**
     * @param[in] file_path The configuration file.
     * @return The configuration. Throws ConfigurationException, saying what is wrong, if it cannot be used.
     */
    [[nodiscard]] static OrderActivityRecorderConfiguration load(const std::string& file_path);
};

} // namespaces

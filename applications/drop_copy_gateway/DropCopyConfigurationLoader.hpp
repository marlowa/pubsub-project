#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>

#include "DropCopyConfiguration.hpp"

namespace drop_copy_gateway {

/**
 * @brief Reads the drop copy service's configuration file.
 */
class DropCopyConfigurationLoader {
  public:
    /**
     * @brief Reads and checks @p file_path.
     *
     * @param[in] file_path The TOML file.
     * @return The configuration. Its trading day is left for the caller to set from the command line.
     * @throws pubsub_itc_fw::ConfigurationException naming the first value missing or wrong.
     */
    [[nodiscard]] static DropCopyConfiguration load(const std::string& file_path);
};

} // namespaces

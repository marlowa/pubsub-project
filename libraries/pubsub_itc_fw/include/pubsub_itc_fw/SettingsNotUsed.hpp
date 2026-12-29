#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <vector>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

namespace pubsub_itc_fw {

/**
 * @brief Logs each setting that is in a component's configuration file and has no effect as the rest of the file stands, with
 *        the reason, so that an operator who changes one can see why nothing happened.
 * @param[in] logger            Where to log.
 * @param[in] settings_not_used What TomlConfiguration::refuse_unread_keys returned.
 */
inline void log_settings_not_used(QuillLogger& logger, const std::vector<std::string>& settings_not_used) {
    for (const std::string& setting : settings_not_used) {
        PUBSUB_LOG(logger, FwLogLevel::Info, "Configuration: not used: {}", setting);
    }
}

} // namespaces

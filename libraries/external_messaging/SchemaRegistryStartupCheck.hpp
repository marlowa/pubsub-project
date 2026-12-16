#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <vector>

#include <pubsub_itc_fw/QuillLogger.hpp>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ProgramTopic.hpp>

namespace external_messaging {

/**
 * @brief Asks the schema registry, if the configured system has one, whether the number configured for each schema a program writes is
 *        the right one. To be called on the main thread while the program starts. It waits for the registry no longer than the
 *        configured limit.
 *
 * @param[in] logger        Where to log the result.
 * @param[in] configuration The program's configuration.
 * @param[in] produces      The topics the program publishes to.
 * @return Why the program must not start, or nothing if it may.
 */
[[nodiscard]] std::string check_registered_schemas(pubsub_itc_fw::QuillLogger& logger, const ExternalMessagingConfiguration& configuration,
                                                   const std::vector<ProgramTopic>& produces);

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>
#include <string_view>

#include <fmt/format.h>

namespace fix_common {

/**
 * @brief The start of the subscriber id by which each instance of the order activity recorder subscribes to the matching
 *        engine publisher's topics. The instance id follows it.
 *
 * The publisher recognises the recorder by it, to measure how far behind the recorder's acknowledgements are
 * (docs/pubsub/oar_external_stream.md, section 13.2).
 */
inline constexpr std::string_view recorder_subscriber_id_prefix = "order_activity_recorder_";

/**
 * @param[in] instance_id The recorder's instance id: 1 for the primary and 2 for the secondary.
 * @return The subscriber id of that instance. The two instances' ids differ, because a publisher takes a second connection with
 *         the same id for the same subscriber connecting again, and closes the first.
 */
inline std::string recorder_subscriber_id(int32_t instance_id) {
    return fmt::format("{}{}", recorder_subscriber_id_prefix, instance_id);
}

/**
 * @param[in] subscriber_id A subscriber id.
 * @return Whether it is the id of an instance of the order activity recorder.
 */
inline bool is_recorder_subscriber_id(std::string_view subscriber_id) {
    return subscriber_id.substr(0, recorder_subscriber_id_prefix.size()) == recorder_subscriber_id_prefix;
}

} // namespaces

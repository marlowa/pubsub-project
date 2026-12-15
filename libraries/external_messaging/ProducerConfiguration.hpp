#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace external_messaging {

/// What a program that publishes is told in its [external_messaging] section (docs/pubsub/oar_external_stream.md, section 10.2).
struct ProducerConfiguration {
    /// With the trading day and the sequence number, what a consumer recognises a repeated event by.
    std::string producer_identity;
    /// Declared names.
    std::vector<std::string> topics;
    /// A publish that has waited this long for its confirmation has failed.
    std::chrono::milliseconds confirmation_timeout{0};
    /// How long to wait after a failure before publishing again.
    std::chrono::milliseconds retry_delay{0};
    /// How long the program may be unable to store events before it tells a person.
    std::chrono::milliseconds cannot_store_alarm_after{0};
    /// With more unconfirmed events than this, the program stops reading.
    int64_t unconfirmed_high_watermark{0};
    /// With fewer than this, it reads again.
    int64_t unconfirmed_low_watermark{0};
};

} // namespaces

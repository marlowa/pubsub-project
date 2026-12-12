#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <string>

namespace kafka_client_test {

/**
 * @brief What one run of the program is asked to do, taken from its command line.
 */
struct TestSettings {
    std::string mode;
    std::string brokers{"localhost:9092"};
    std::string topic{"events"};

    // How many events to publish, numbered from 1, and how many of them to publish each second.
    int64_t count{60'000};
    int64_t rate{2000};

    // The size of an ordinary event, and the number of the one event made much larger than the rest, or 0 for none.
    int64_t event_size{200};
    int64_t oversized_event{0};

    // The limit of time given to librdkafka as message.timeout.ms, and the one this program enforces itself. 0 is no limit.
    std::chrono::milliseconds library_limit{0};
    std::chrono::milliseconds own_limit{2000};

    // How long after noticing a failure the program closes its producer. A busy or paused program reacts late in this way.
    std::chrono::milliseconds reaction_delay{0};
    std::chrono::milliseconds retry_delay{100};

    // librdkafka's own settings, under its own names for them with underscores in place of the dots.
    std::string enable_gapless_guarantee{"true"};
    std::string max_in_flight{"5"};
    std::string linger_ms{"5"};
    std::string batch_num_messages{"10000"};
    std::string batch_size{"1000000"};
    std::string socket_timeout_ms{"10000"};
    std::string topic_metadata_refresh_interval_ms{"10000"};
};

} // namespaces

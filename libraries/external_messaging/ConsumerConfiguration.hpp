#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <vector>

#include <external_messaging/ConsumerStart.hpp>

namespace external_messaging {

/// What a program that consumes is told in its [external_messaging] section (docs/pubsub/oar_external_stream.md, section 10.3).
struct ConsumerConfiguration {
    /// Declared names.
    std::vector<std::string> topics;
    /// The name under which the external messaging system remembers how far the program has read.
    std::string consumer_name;
    ConsumerStart start_when_no_saved_position{ConsumerStart::Oldest};
};

} // namespaces

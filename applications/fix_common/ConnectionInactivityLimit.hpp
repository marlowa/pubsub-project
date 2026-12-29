#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>

namespace fix_common {

/**
 * @brief How long a client's connection to a gateway may carry nothing from the client before the gateway closes it.
 *
 * A client that is well sends at least a heartbeat in each of its heartbeat intervals. So a client must ask for an interval shorter than
 * this, and a gateway refuses the Logon of one that does not: its connection would be closed although nothing was wrong with it.
 */
inline constexpr std::chrono::seconds connection_inactivity_limit{600};

} // namespaces

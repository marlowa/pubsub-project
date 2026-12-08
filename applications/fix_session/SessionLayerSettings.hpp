#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <string>

namespace fix_session {

/**
 * @brief The settings of the FIX session layer that differ between the programs that use it.
 */
struct SessionLayerSettings {
    /// The name the session layer's log lines begin with, the name of the program's thread.
    std::string log_name;
    /// How long a new connection has to send its Logon.
    std::chrono::seconds logon_timeout{10};
    /// How long to wait for the far side to answer a ResendRequest before asking again.
    std::chrono::seconds resend_request_retry_interval{5};
    /// How many ResendRequests are sent for one gap before the session is ended.
    int resend_requests_most{3};
};

} // namespaces

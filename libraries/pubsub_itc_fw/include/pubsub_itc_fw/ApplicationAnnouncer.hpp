#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstring>
#include <string>

#include <unistd.h>

#include <pubsub_itc_fw/BuildInfo.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

namespace pubsub_itc_fw {

class ApplicationAnnouncer {
  public:
    static void announce(const QuillLogger& logger, const std::string& app_name) {
        std::array<char, 256> hostname{};
        if (gethostname(hostname.data(), hostname.size() - 1) != 0) {
            std::strncpy(hostname.data(), "unknown", hostname.size() - 1);
        }
        PUBSUB_LOG(logger, FwLogLevel::Info, "{}: version={} pid={} built={} branch={} sha={} host={}", app_name, BuildInfo::version,
                   static_cast<int>(getpid()), BuildInfo::build_datetime, BuildInfo::git_branch, BuildInfo::git_sha, hostname.data());
    }
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <memory>
#include <vector>

#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>

#include "DropCopyConfiguration.hpp"
#include "DropCopyScope.hpp"
#include "DropCopyThread.hpp"
#include "SessionNumbers.hpp"

namespace drop_copy_gateway {

/**
 * @brief The drop copy service's process: it listens for the drop copy clients, registers the services the sessions
 *        connect to (the authentication service, and each session's own connections to the two matching engine
 *        publishers), creates the DropCopyThread and runs the reactor (docs/venue/drop_copy.md).
 */
class DropCopy {
  public:
    /// The reactor thread and the one DropCopyThread. Answered to deploy.py with --hot-path-thread-count; see
    /// HotPathThreadCount.hpp.
    static constexpr size_t hot_path_thread_count = 2;

    DropCopy(DropCopyConfiguration config, std::unique_ptr<pubsub_itc_fw::QuillLogger> logger, DropCopyScope scope, std::vector<SessionNumbers> numbers);

    [[nodiscard]] int run() const;

  private:
    DropCopyConfiguration config_;
    std::unique_ptr<pubsub_itc_fw::QuillLogger> logger_;
    pubsub_itc_fw::ServiceRegistry service_registry_;
    pubsub_itc_fw::ReactorConfiguration reactor_configuration_;
    std::unique_ptr<pubsub_itc_fw::Reactor> reactor_;
    std::shared_ptr<DropCopyThread> thread_;
};

} // namespaces

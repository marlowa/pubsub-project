#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <memory>

#include <external_messaging/ProducerFactory.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>

#include "OrderActivityRecorderConfiguration.hpp"
#include "RecorderThread.hpp"

namespace order_activity_recorder {

/**
 * @brief The order activity recorder's process: it registers the matching engine publishers as services, creates the RecorderThread
 *        with a producer for the external messaging system the configuration names, and runs the reactor.
 */
class OrderActivityRecorder {
  public:
    /// The reactor thread and the one RecorderThread. The thread that collects Kafka's reports stays on the background cores. Answered to deploy.py with
    /// --hot-path-thread-count; see HotPathThreadCount.hpp.
    static constexpr size_t hot_path_thread_count = 2;

    OrderActivityRecorder(OrderActivityRecorderConfiguration config, std::unique_ptr<pubsub_itc_fw::QuillLogger> logger);

    /**
     * @return The process's exit status.
     */
    [[nodiscard]] int run() const;

  private:
    OrderActivityRecorderConfiguration config_;
    std::unique_ptr<pubsub_itc_fw::QuillLogger> logger_;
    pubsub_itc_fw::ServiceRegistry service_registry_;
    pubsub_itc_fw::ReactorConfiguration reactor_configuration_;
    // Before the reactor, whose threads use what it makes.
    std::unique_ptr<external_messaging::ProducerFactory> producer_factory_;
    std::unique_ptr<pubsub_itc_fw::Reactor> reactor_;
    std::shared_ptr<RecorderThread> thread_;
};

} // namespaces

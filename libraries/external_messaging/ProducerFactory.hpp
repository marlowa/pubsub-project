#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <functional>
#include <memory>

#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingProducerInterface.hpp>
#include <external_messaging/ProducerReportSender.hpp>

namespace external_messaging {

/**
 * @brief Makes the producer for the external messaging system that the configuration chooses.
 *
 * It is made before the reactor runs, because a system's implementation may need a thread of its own, which has to be registered
 * with the reactor before then.
 */
class ProducerFactory {
  public:
    /**
     * @param[in] logger         Where to log.
     * @param[in] reactor        The reactor, not yet running, of the thread that will publish.
     * @param[in] configuration  The configuration, which must have a producer's part.
     * @param[in] helper_thread  The number a thread is to have if the implementation needs one.
     */
    ProducerFactory(pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor, const ExternalMessagingConfiguration& configuration,
                    pubsub_itc_fw::ThreadID helper_thread);

    /**
     * @param[in] sender Where the producer's reports go.
     * @return The producer. Called once, on the thread that will publish.
     */
    [[nodiscard]] std::unique_ptr<ExternalMessagingProducerInterface> make(ProducerReportSender sender) const {
        return make_(sender);
    }

  private:
    std::function<std::unique_ptr<ExternalMessagingProducerInterface>(ProducerReportSender)> make_;
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <memory>
#include <utility>

#include <pubsub_itc_fw/EventHandler.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

#include <external_messaging/WakeUpDescriptor.hpp>

namespace external_messaging {

/**
 * @brief Runs on the reactor's thread, and tells the KafkaReportThread that there is something for it to collect.
 *
 * It calls nothing of librdkafka's (docs/pubsub/oar_external_stream.md, section 3.3). It is registered before the reactor runs,
 * because after that only the reactor's own thread may change the reactor's table of handlers.
 */
class KafkaWakeUpHandler : public pubsub_itc_fw::EventHandler {
  public:
    /**
     * @param[in] reactor    The reactor this is registered with.
     * @param[in] receiver   The thread to wake.
     * @param[in] descriptor What to watch.
     */
    KafkaWakeUpHandler(pubsub_itc_fw::Reactor& reactor, pubsub_itc_fw::ThreadID receiver, std::shared_ptr<WakeUpDescriptor> descriptor)
        : reactor_(reactor), receiver_(receiver), descriptor_(std::move(descriptor)) {}

    bool handle_event([[maybe_unused]] uint32_t events) override {
        // Cleared first, so that whatever arrives from now on makes it readable again.
        descriptor_->clear();
        reactor_.route_message(receiver_, pubsub_itc_fw::EventMessage::create_itc_message(receiver_, nullptr, 0));
        return true;
    }

    [[nodiscard]] int get_fd() const override {
        return descriptor_->get();
    }

  private:
    pubsub_itc_fw::Reactor& reactor_;
    pubsub_itc_fw::ThreadID receiver_;
    std::shared_ptr<WakeUpDescriptor> descriptor_;
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <memory>
#include <thread>
#include <utility>

#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>

#include <external_messaging/ProducerReport.hpp>

namespace external_messaging {

/**
 * @brief Puts a producer's reports on the queue of the thread that publishes through it.
 *
 * It can be used from any thread, including one that a client library runs. The receiving thread handles the report in
 * on_itc_message(), and takes it with pubsub_itc_fw::take_carried<ProducerReport>().
 */
class ProducerReportSender {
  public:
    /**
     * @param[in] reactor   The reactor of the receiving thread. It must outlive this object.
     * @param[in] receiver  The receiving thread.
     */
    ProducerReportSender(pubsub_itc_fw::Reactor& reactor, pubsub_itc_fw::ThreadID receiver) : reactor_(reactor), receiver_(receiver) {}

    /**
     * @brief Puts a report on the receiving thread's queue. Never called on the receiving thread itself.
     *
     * A thread may make its producer as soon as it is told that it is ready, which is just before the reactor finishes
     * starting and accepts messages. A report sent in that moment waits for it. One sent when the reactor has stopped is
     * discarded, because nobody is left to receive it.
     *
     * @param[in] report The report, which becomes the receiving thread's.
     */
    void send(std::unique_ptr<ProducerReport> report) {
        while (!reactor_.is_initialized()) {
            if (reactor_.is_finished()) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        reactor_.route_message(receiver_, pubsub_itc_fw::carry(receiver_, std::move(report)));
    }

  private:
    pubsub_itc_fw::Reactor& reactor_;
    pubsub_itc_fw::ThreadID receiver_;
};

} // namespaces

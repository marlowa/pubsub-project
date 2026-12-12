#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>

#include <librdkafka/rdkafkacpp.h>

namespace kafka_client_test {

/**
 * @brief Collects librdkafka's report on each event: that it was stored, or why it was not.
 *
 * librdkafka calls this from inside poll() and flush(), on the thread that calls them.
 */
class DeliveryReports : public RdKafka::DeliveryReportCb {
  public:
    /**
     * @brief Starts with every event up to one number taken as confirmed.
     * @param[in] last_confirmed The number of the last event known to be stored.
     */
    explicit DeliveryReports(int64_t last_confirmed) : last_confirmed_(last_confirmed) {}

    /**
     * @brief Takes librdkafka's report on one event. The event's number is in the message's opaque pointer.
     * @param[in] message The event, with its error if it was not stored.
     */
    void dr_cb(RdKafka::Message& message) override {
        if (message.err() == RdKafka::ERR_NO_ERROR) {
            last_confirmed_ = static_cast<int64_t>(reinterpret_cast<intptr_t>(message.msg_opaque()));
        } else if (failure_.empty()) {
            failure_ = message.errstr();
        }
    }

    /**
     * @brief The number of the last event librdkafka reported as stored.
     */
    [[nodiscard]] int64_t last_confirmed() const {
        return last_confirmed_;
    }

    /**
     * @brief The reason the first failed event failed, or an empty string if none has.
     */
    [[nodiscard]] const std::string& failure() const {
        return failure_;
    }

  private:
    int64_t last_confirmed_{0};
    std::string failure_;
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace matching_engine_publisher {

/**
 * @brief Decides when a matching engine publisher started with --replay stops, and whether it reports that the day is still
 *        incomplete in the external messaging system (docs/pubsub/oar_external_stream.md, section 13.8).
 *
 * A replay publishes a trading day that has ended again, from a copy of an archived WAL of that day, for the order activity
 * recorder to publish to its replay topic. The whole day is in the WAL from the start, so the publisher's wait on a trading day,
 * counted from the end-of-day end, does not fit: the recorder may take many minutes to publish the day. Instead the recorder
 * decides when the day is done. It stops once the external messaging system has confirmed every event of the day, or once its
 * own end_of_day_wait has passed after the day's end. The publisher follows it: once the recorder has subscribed and then is no
 * longer subscribed, the publisher stops. The recorder counts as subscribed while it is subscribed to either of the publisher's topics
 * it reads, the execution reports or the technical events. It always subscribes to the technical events, because the end of the day
 * is one of them, but it subscribes to the execution reports only when the day has any; a day with none is complete as soon as the
 * recorder has stopped. If the recorder had acknowledged the day's last execution report, the day has been
 * published again, and the publisher stops as at the end of a day. If not, it reports that the day is still incomplete, and
 * stops as for a failure, so that its exit status tells the procedure that started the replay.
 *
 * The publisher looks at the subscriptions only from time to time, and a recorder with little or nothing to publish can subscribe
 * and stop between two looks, so the publisher also says when a subscription request from the recorder arrives.
 *
 * Until the recorder has subscribed, there is nothing to decide. The procedure that started the replay stops the publisher if
 * the recorder stops without ever subscribing.
 *
 * This class only decides. The publisher stops, and writes the log records.
 */
class ReplayStop {
  public:
    /// What the publisher should do now.
    enum class Decision : uint8_t {
        NothingYet,                 ///< The recorder has not yet subscribed, or is still subscribed, or the decision has been made already.
        Stop,                       ///< The recorder acknowledged every execution report of the day before it stopped.
        StopWithTheRecordIncomplete ///< The recorder stopped first. Report at Critical that the day is still incomplete, then stop.
    };

    /// Records that a subscription request from the recorder has arrived, to either topic.
    void recorder_subscribed() {
        recorder_has_subscribed_ = true;
    }

    /**
     * @brief What the publisher should do now. Returns Stop or StopWithTheRecordIncomplete only once.
     *
     * @param[in] recorder_subscribed  Whether the recorder is subscribed now to the execution_reports topic or the technical_events topic.
     * @param[in] acknowledged_through The last execution report the recorder has acknowledged.
     * @param[in] last_report          The day's last execution report: the newest in the WAL, or 0 if the day has none.
     */
    Decision decide(bool recorder_subscribed, int64_t acknowledged_through, int64_t last_report) {
        if (decided_) {
            return Decision::NothingYet;
        }
        if (recorder_subscribed) {
            recorder_has_subscribed_ = true;
            return Decision::NothingYet;
        }
        if (!recorder_has_subscribed_) {
            return Decision::NothingYet;
        }
        decided_ = true;
        return acknowledged_through >= last_report ? Decision::Stop : Decision::StopWithTheRecordIncomplete;
    }

  private:
    bool recorder_has_subscribed_{false};
    bool decided_{false};
};

} // namespaces

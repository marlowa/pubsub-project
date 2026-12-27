#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>

#include <external_messaging/ExternalMessagingProducerInterface.hpp>
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/TestMessagingSystem.hpp>

namespace external_messaging {

/**
 * @brief The implementation of the producer for tests, which publishes to a TestMessagingSystem.
 *
 * It sends its reports from a thread of its own, as a real client library does, so that a build with ThreadSanitizer checks
 * the hand-over between the threads (docs/pubsub/oar_external_stream.md, section 3.3).
 */
class TestProducer : public ExternalMessagingProducerInterface {
  public:
    /// Stops the producer's thread and waits for it.
    ~TestProducer() override;

    /**
     * @param[in] system            Where the messages go. It must outlive this object.
     * @param[in] sender            Where the reports go.
     * @param[in] producer_identity The identity every message carries.
     */
    TestProducer(TestMessagingSystem& system, ProducerReportSender sender, std::string producer_identity);

    TestProducer(const TestProducer&) = delete;
    TestProducer& operator=(const TestProducer&) = delete;

    [[nodiscard]] std::tuple<PublishOutcome, std::string> publish(const ExternalMessage& message) override;
    void request_last_stored_event(DeclaredTopic topic) override;
    [[nodiscard]] int64_t start_producer() override;
    [[nodiscard]] int64_t only_read(DeclaredTopic topic) override;

  private:
    using Reports = std::vector<std::unique_ptr<ProducerReport>>;

    enum class Use : uint8_t {
        Nothing, // Neither start_producer() nor only_read() has been called.
        Publishing,
        OnlyReading
    };

    void run();

    // The functions from here to the data are called with the system's mutex held.
    [[nodiscard]] int64_t start(Use use);
    [[nodiscard]] Reports take_reports();
    void answer_requests(Reports& reports);
    void store_waiting(Reports& reports);
    [[nodiscard]] std::unique_ptr<ProducerReport> make_report(ProducerReport::Kind kind) const;

    TestMessagingSystem& system_;
    ProducerReportSender sender_;
    const std::string producer_identity_;

    // All of this is guarded by the system's mutex.
    Use use_{Use::Nothing};
    int64_t producer_number_{0};
    std::deque<StoredTestMessage> waiting_;
    std::vector<std::string> topics_asked_about_;
    int64_t messages_stored_{0};
    int64_t messages_confirmed_{0};
    int32_t last_stored_trading_day_{0};
    int64_t last_stored_seq_no_{0};
    bool broken_{false};
    bool connection_reported_{false};
    bool stopping_{false};

    pubsub_itc_fw::ThreadWithJoinTimeout thread_;
};

} // namespaces

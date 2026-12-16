#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <external_messaging/ExternalMessagingProducerInterface.hpp>
#include <external_messaging/KafkaClient.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/KafkaReportThread.hpp>
#include <external_messaging/ProducerReportSender.hpp>

namespace external_messaging {

/// The implementation of the producer that publishes to Kafka, with librdkafka (docs/pubsub/oar_external_stream.md).
class KafkaProducer : public ExternalMessagingProducerInterface {
  public:
    /// Discards what has not been confirmed. Nothing waits for Kafka.
    ~KafkaProducer() override;

    /**
     * @param[in] connection        How to reach Kafka.
     * @param[in] properties        librdkafka's properties, from make_producer_properties().
     * @param[in] report_thread     The thread that collects the reports.
     * @param[in] sender            Where the reports go.
     * @param[in] producer_identity The identity every message carries.
     */
    KafkaProducer(KafkaConnectionConfiguration connection, KafkaProperties properties, std::shared_ptr<KafkaReportThread> report_thread,
                  ProducerReportSender sender, std::string producer_identity);

    KafkaProducer(const KafkaProducer&) = delete;
    KafkaProducer& operator=(const KafkaProducer&) = delete;

    [[nodiscard]] std::tuple<PublishOutcome, std::string> publish(const ExternalMessage& message) override;
    void request_last_stored_event(DeclaredTopic topic) override;
    [[nodiscard]] int64_t start_again() override;
    [[nodiscard]] int64_t producer_number() const override;

  private:
    void make_client();
    [[nodiscard]] std::string full_name(DeclaredTopic topic) const;
    [[nodiscard]] int32_t registry_id_of(std::string_view schema_name, int32_t schema_version) const;
    [[nodiscard]] std::tuple<PublishOutcome, std::string> outcome_of(rd_kafka_resp_err_t error, const std::string& description) const;

    const KafkaConnectionConfiguration connection_;
    const KafkaProperties properties_;
    const std::shared_ptr<KafkaReportThread> report_thread_;
    const ProducerReportSender sender_;
    const std::string producer_identity_;

    int64_t producer_number_{1};
    // Null if it could not be made, for the reason given. It is then tried again each time the last event is asked for.
    std::shared_ptr<KafkaClient> client_;
    std::string no_client_reason_;
    // How many messages the present client has accepted.
    int64_t messages_accepted_{0};
    std::vector<uint8_t> payload_buffer_;
};

} // namespaces

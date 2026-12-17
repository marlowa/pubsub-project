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
     * @param[in] connection          How to reach Kafka.
     * @param[in] producer_properties librdkafka's properties for publishing, from make_producer_properties().
     * @param[in] watching_properties Those for only reading, from make_watching_properties().
     * @param[in] report_thread       The thread that collects the reports.
     * @param[in] sender              Where the reports go.
     * @param[in] producer_identity   The identity every message carries.
     */
    KafkaProducer(KafkaConnectionConfiguration connection, KafkaProperties producer_properties, KafkaProperties watching_properties,
                  std::shared_ptr<KafkaReportThread> report_thread, ProducerReportSender sender, std::string producer_identity);

    KafkaProducer(const KafkaProducer&) = delete;
    KafkaProducer& operator=(const KafkaProducer&) = delete;

    [[nodiscard]] std::tuple<PublishOutcome, std::string> publish(const ExternalMessage& message) override;
    void request_last_stored_event(DeclaredTopic topic) override;
    [[nodiscard]] int64_t start_producer() override;
    [[nodiscard]] int64_t only_read(DeclaredTopic topic) override;

  private:
    void let_go_of_client();
    void make_client();
    // Has the report thread collect from client_, which may be null, and let go of the client before it.
    void collect_from_client();
    [[nodiscard]] std::string full_name(DeclaredTopic topic) const;
    [[nodiscard]] int32_t registry_id_of(std::string_view schema_name, int32_t schema_version) const;
    [[nodiscard]] std::tuple<PublishOutcome, std::string> outcome_of(rd_kafka_resp_err_t error, const std::string& description) const;

    const KafkaConnectionConfiguration connection_;
    const KafkaProperties producer_properties_;
    const KafkaProperties watching_properties_;
    const std::shared_ptr<KafkaReportThread> report_thread_;
    const ProducerReportSender sender_;
    const std::string producer_identity_;

    // How many times start_producer() and only_read() have been called.
    int64_t producer_number_{0};
    // Whether the last of those calls was to start_producer().
    bool publishing_{false};
    // Null before the first of them, and if a client could not be made, for the reason given. A producer is then tried again each
    // time the last event is asked for.
    std::shared_ptr<KafkaClient> client_;
    std::string no_client_reason_;
    // How many messages the present client has accepted.
    int64_t messages_accepted_{0};
    std::vector<uint8_t> payload_buffer_;
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/GaugeHandle.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerID.hpp>

#include <external_messaging/KafkaClient.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/KafkaRequest.hpp>
#include <external_messaging/KafkaRequestList.hpp>
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/WakeUpDescriptor.hpp>

namespace external_messaging {

/**
 * @brief Collects what librdkafka has to say about the messages a KafkaProducer publishes, and passes it to the thread that
 *        publishes them as ProducerReports (docs/pubsub/oar_external_stream.md, section 3.3).
 *
 * It also finds the last event stored on a topic, and destroys clients that have been replaced. It never waits inside librdkafka:
 * it is woken when there is something to collect, and collects until there is nothing left. When CPU pinning is on it stays on the
 * background cores, and so do the threads that librdkafka starts.
 */
class KafkaReportThread : public pubsub_itc_fw::ApplicationThread {
  public:
    /// How long to look for the last event stored before reporting that it cannot be found.
    static constexpr auto last_event_time_limit = std::chrono::seconds{10};

    /**
     * @brief Makes the thread and registers it and its handler with the reactor, which must not be running yet.
     *
     * @param[in] logger            Where to log.
     * @param[in] reactor           The reactor.
     * @param[in] thread_id         The number the thread is to have.
     * @param[in] reader_properties The properties of the clients that read the last event stored.
     * @return The thread.
     */
    [[nodiscard]] static std::shared_ptr<KafkaReportThread> add_to(pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                                                                   pubsub_itc_fw::ThreadID thread_id, KafkaProperties reader_properties);

    /// Use add_to().
    KafkaReportThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor, pubsub_itc_fw::ThreadID thread_id,
                      KafkaProperties reader_properties, std::shared_ptr<WakeUpDescriptor> wake_up);

    /**
     * @brief Asks for something. Called by the thread that publishes, which need not wait for the reactor to finish starting.
     *
     * @param[in] request What is asked for.
     */
    void ask(std::unique_ptr<KafkaRequest> request);

    /// What a client that this thread is to collect from has to write to.
    [[nodiscard]] const std::shared_ptr<WakeUpDescriptor>& wake_up() const {
        return wake_up_;
    }

  protected:
    void on_app_ready_event() override;
    void on_termination_event(const std::string& reason) override;
    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_timer_event(pubsub_itc_fw::TimerID id) override;

  private:
    using Clock = std::chrono::steady_clock;

    // What has been reported about the present client's connection.
    enum class ConnectionReported : uint8_t { Nothing, Connected, Disconnected };

    void collect();
    void take_requests();
    void collect_from(KafkaRequest& request);
    void look_for_last_event(const KafkaRequest& request);

    void on_client_event(rd_kafka_event_t& event);
    void on_delivery_reports(rd_kafka_event_t& event);
    void on_not_stored(const rd_kafka_message_t& message);
    void on_statistics(const std::string& statistics);

    void on_reader_event(rd_kafka_event_t& event);
    void on_reader_error(rd_kafka_resp_err_t error, const std::string& description);
    void on_topic_described(rd_kafka_event_t& event);
    void on_last_message(const rd_kafka_message_t& message);
    void finish_looking(std::unique_ptr<ProducerReport> answer);
    void report_last_event_unknown(const std::string& reason);

    void log_from_kafka(rd_kafka_event_t& event);
    [[nodiscard]] std::unique_ptr<ProducerReport> make_report(ProducerReport::Kind kind) const;

    const KafkaProperties reader_properties_;
    const std::shared_ptr<WakeUpDescriptor> wake_up_;
    KafkaRequestList requests_;

    // The client that publishes, or that only watches while this program is not publishing. Its reports go to sender_.
    std::shared_ptr<KafkaClient> client_;
    std::unique_ptr<ProducerReportSender> sender_;
    int64_t producer_number_{0};
    int64_t messages_confirmed_{0};
    ConnectionReported connection_reported_{ConnectionReported::Nothing};
    std::string last_error_;
    // How many of the Kafka cluster's machines the client is connected to, as its latest statistics said.
    pubsub_itc_fw::GaugeHandle machines_connected_gauge_;

    // Present while the last event stored is being looked for.
    std::unique_ptr<KafkaClient> reader_;
    std::string topic_being_read_;
    std::string reader_error_;
    Clock::time_point give_up_reading_at_;
    bool last_event_reported_{false};
};

} // namespaces

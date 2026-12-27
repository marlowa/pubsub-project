#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <memory>
#include <string>
#include <tuple>

#include <atomic>

#include <librdkafka/rdkafka.h>

#include <external_messaging/KafkaDeleter.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/WakeUpDescriptor.hpp>

namespace external_messaging {

/**
 * @brief One client of librdkafka's, and the queue that everything it has to say arrives on.
 *
 * One thread publishes through a producer while another collects its reports, which librdkafka allows. Destroying a client waits for
 * librdkafka's threads to end, so it is left to the thread that collects the reports.
 */
class KafkaClient {
  public:
    /// What the client does.
    enum class Role : uint8_t { Producer, Reader };

    /// One thing the client has to say. Null when there is nothing.
    using Event = std::unique_ptr<rd_kafka_event_t, KafkaDeleter>;

    ~KafkaClient();

    KafkaClient(const KafkaClient&) = delete;
    KafkaClient& operator=(const KafkaClient&) = delete;

    /**
     * @brief Makes a client, which begins to connect by itself.
     *
     * @param[in] role       What the client does.
     * @param[in] properties librdkafka's properties.
     * @param[in] wake_up    Written to whenever an event arrives on a queue that was empty.
     * @return The client, or null and what went wrong.
     */
    [[nodiscard]] static std::tuple<std::unique_ptr<KafkaClient>, std::string> create(Role role, const KafkaProperties& properties,
                                                                                      std::shared_ptr<WakeUpDescriptor> wake_up);

    [[nodiscard]] rd_kafka_t* get() const {
        return client_;
    }

    /// Takes the next event from the queue, without waiting for one.
    [[nodiscard]] Event next_event() const {
        return Event(rd_kafka_queue_poll(queue_.get(), 0));
    }

    /**
     * @brief For a reader: asks for the last message on a topic. It, or the end of the topic if there is none, arrives as an event.
     *
     * @param[in] topic The topic's full name.
     * @return What went wrong, or nothing.
     */
    [[nodiscard]] std::string read_last_message(const std::string& topic);

    /**
     * @brief For a reader that is to read nothing: has librdkafka keep itself informed about a topic. With no topic to ask
     *        about, librdkafka would have no reason to stay connected.
     *
     * @param[in] topic The topic's full name.
     * @return What went wrong, or nothing.
     */
    [[nodiscard]] std::string watch(const std::string& topic);

    /// For a producer: records that it can publish nothing more. Callable from any thread, as is_broken() is.
    void mark_broken() {
        broken_.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool is_broken() const {
        return broken_.load(std::memory_order_acquire);
    }

    /// For a producer: discards every message not yet confirmed, and sends no more.
    void discard_messages();

    /// The error that has ended a producer for good, or nothing.
    [[nodiscard]] std::string fatal_error() const;

  private:
    KafkaClient(rd_kafka_t* client, std::shared_ptr<WakeUpDescriptor> wake_up);

    // Before the client, which writes to it, has gone.
    std::shared_ptr<WakeUpDescriptor> wake_up_;
    rd_kafka_t* client_;
    std::unique_ptr<rd_kafka_queue_t, KafkaDeleter> queue_;
    rd_kafka_topic_t* topic_{nullptr};
    // Whether reading of the topic was begun, and so has to be stopped.
    bool reading_{false};
    std::atomic<bool> broken_{false};
};

} // namespaces

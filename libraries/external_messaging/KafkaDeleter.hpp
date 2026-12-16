#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <librdkafka/rdkafka.h>

namespace external_messaging {

/// Frees what librdkafka's functions return, for use with std::unique_ptr.
struct KafkaDeleter {
    void operator()(rd_kafka_conf_t* configuration) const {
        rd_kafka_conf_destroy(configuration);
    }
    void operator()(rd_kafka_queue_t* queue) const {
        rd_kafka_queue_destroy(queue);
    }
    void operator()(rd_kafka_event_t* event) const {
        rd_kafka_event_destroy(event);
    }
    void operator()(rd_kafka_headers_t* headers) const {
        rd_kafka_headers_destroy(headers);
    }
    void operator()(rd_kafka_error_t* error) const {
        rd_kafka_error_destroy(error);
    }
};

} // namespaces

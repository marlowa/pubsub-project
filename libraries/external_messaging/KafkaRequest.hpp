#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <memory>
#include <string>

#include <external_messaging/KafkaClient.hpp>
#include <external_messaging/ProducerReportSender.hpp>

namespace external_messaging {

/// What a KafkaProducer asks of the KafkaReportThread.
struct KafkaRequest {
    enum class Kind : uint8_t {
        CollectReports,     ///< Collect the reports of this client from now on, and let go of the one before it.
        FindLastStoredEvent ///< Find the last event stored on the topic, and report it.
    };

    Kind kind{Kind::CollectReports};
    /// Which producer asks. Every report that follows carries this number.
    int64_t producer_number{0};
    /// CollectReports: the client, or null if there is none to replace the old one.
    std::shared_ptr<KafkaClient> client;
    /// CollectReports: where the reports go.
    std::unique_ptr<ProducerReportSender> sender;
    /// FindLastStoredEvent: the topic's full name.
    std::string topic;
    /// FindLastStoredEvent: why the question cannot be asked, or nothing. It is reported as the answer.
    std::string problem;

    /// Used by KafkaRequestList only: the request made before this one.
    KafkaRequest* older{nullptr};
};

} // namespaces

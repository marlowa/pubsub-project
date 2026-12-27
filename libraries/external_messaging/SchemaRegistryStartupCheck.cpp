// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <external_messaging/SchemaRegistryStartupCheck.hpp>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/ProgramTopic.hpp>
#include <external_messaging/RegisteredSchema.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>

#ifdef EXTERNAL_MESSAGING_HAS_KAFKA
#include <external_messaging/RegisteredSchemaCheck.hpp>
#include <external_messaging/SchemaRegistryClient.hpp>
#endif

namespace external_messaging {

std::string check_registered_schemas([[maybe_unused]] pubsub_itc_fw::QuillLogger& logger, const ExternalMessagingConfiguration& configuration,
                                     [[maybe_unused]] const std::vector<ProgramTopic>& produces) {
    if (configuration.system != ExternalMessagingSystem::Kafka) {
        return "";
    }
#ifdef EXTERNAL_MESSAGING_HAS_KAFKA
    const KafkaConnectionConfiguration& kafka = pubsub_itc_fw::required_value(configuration.kafka, "SchemaRegistryStartupCheck: the Kafka settings");
    const SchemaRegistryClient client(kafka.registry);
    const RegisteredSchemaCheck schema_check(
        logger, [&client](int32_t registry_id, std::chrono::milliseconds time_limit) { return client.fetch_schema(registry_id, time_limit); },
        kafka.registry.startup_check_timeout);
    for (const RegisteredSchema& registered : kafka.schemas) {
        // The configuration loader has checked that the program writes every schema listed.
        const auto written = std::find_if(produces.begin(), produces.end(),
                                          [&registered](const ProgramTopic& program_topic) { return program_topic.message_type == registered.message_type; });
        std::string refusal = schema_check.check(registered, written->avro_schema);
        if (!refusal.empty()) {
            return refusal;
        }
    }
#endif
    return "";
}

} // namespaces

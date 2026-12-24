// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <external_messaging/ExternalMessagingConfiguration.hpp>

#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <external_messaging/ConsumerStart.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/KafkaAuthentication.hpp>
#include <external_messaging/RegisteredSchema.hpp>

namespace external_messaging {

namespace {

// Says whether there is a password without showing it, or how long it is.
std::string_view hidden(const std::string& password) {
    return password.empty() ? "" : "********";
}

} // un-named namespace

std::vector<std::string> ExternalMessagingConfiguration::describe() const {
    std::vector<std::string> lines;
    lines.push_back(fmt::format("system = {}", to_string(system)));
    if (producer.has_value()) {
        lines.push_back(fmt::format("producer_identity = {}", producer->producer_identity));
        lines.push_back(fmt::format("producer_topics = {}", fmt::join(producer->topics, ", ")));
        lines.push_back(fmt::format("confirmation_timeout = {}ms", producer->confirmation_timeout.count()));
        lines.push_back(fmt::format("retry_delay = {}ms", producer->retry_delay.count()));
        lines.push_back(fmt::format("cannot_store_alarm_after = {}ms", producer->cannot_store_alarm_after.count()));
        lines.push_back(fmt::format("unconfirmed_high_watermark = {}", producer->unconfirmed_high_watermark));
        lines.push_back(fmt::format("unconfirmed_low_watermark = {}", producer->unconfirmed_low_watermark));
    }
    if (consumer.has_value()) {
        lines.push_back(fmt::format("consumer_topics = {}", fmt::join(consumer->topics, ", ")));
        lines.push_back(fmt::format("consumer_name = {}", consumer->consumer_name));
        lines.push_back(fmt::format("start_when_no_saved_position = {}", to_string(consumer->start_when_no_saved_position)));
    }
    if (kafka.has_value()) {
        lines.push_back(fmt::format("kafka.bootstrap_servers = {}", fmt::join(kafka->bootstrap_servers, ", ")));
        lines.push_back(fmt::format("kafka.topic_prefix = {}", kafka->topic_prefix));
        lines.push_back(fmt::format("kafka.trusted_certificates_file = {}", kafka->trusted_certificates_file));
        lines.push_back(fmt::format("kafka.authentication = {}", to_string(kafka->authentication)));
        if (kafka->authentication == KafkaAuthentication::ScramSha512) {
            lines.push_back(fmt::format("kafka.username = {}", kafka->username));
            lines.push_back(fmt::format("kafka password = {}", hidden(kafka->password)));
        } else if (kafka->authentication == KafkaAuthentication::Kerberos) {
            lines.push_back(fmt::format("kafka.kerberos_principal = {}", kafka->kerberos_principal));
            lines.push_back(fmt::format("kafka.kerberos_keytab_file = {}", kafka->kerberos_keytab_file));
            lines.push_back(fmt::format("kafka.kerberos_renewal_interval = {}ms", kafka->kerberos_renewal_interval.count()));
        } else {
            lines.push_back(fmt::format("kafka.client_certificate_file = {}", kafka->client_certificate_file));
            lines.push_back(fmt::format("kafka.client_key_file = {}", kafka->client_key_file));
        }
        lines.push_back(fmt::format("kafka.compress_events = {}", kafka->compress_events));
        lines.push_back(fmt::format("kafka.registry.url = {}", kafka->registry.url));
        lines.push_back(fmt::format("kafka.registry.trusted_certificates_file = {}", kafka->registry.trusted_certificates_file));
        lines.push_back(fmt::format("kafka.registry.username = {}", kafka->registry.username));
        lines.push_back(fmt::format("kafka registry password = {}", hidden(kafka->registry.password)));
        lines.push_back(fmt::format("kafka.registry.startup_check_timeout = {}ms", kafka->registry.startup_check_timeout.count()));
        for (const RegisteredSchema& schema : kafka->schemas) {
            lines.push_back(fmt::format("kafka schema {} version {} has registry_id {}", schema.message_type, schema.version, schema.registry_id));
        }
    }
    return lines;
}

} // namespaces

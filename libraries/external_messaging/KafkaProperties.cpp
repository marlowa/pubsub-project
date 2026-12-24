// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <utility>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <external_messaging/KafkaProperties.hpp>

#include <external_messaging/ExternalMessagingConfigurationLoader.hpp>
#include <external_messaging/KafkaAuthentication.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>

namespace external_messaging {

namespace {

// Makes librdkafka say once a second which brokers it is connected to, which is how the program learns whether any can be reached.
const std::pair<std::string, std::string> report_connections_every_second{"statistics.interval.ms", "1000"};

KafkaProperties make_connection_properties(const KafkaConnectionConfiguration& connection, const std::string& client_id) {
    KafkaProperties properties{
        {"bootstrap.servers", fmt::format("{}", fmt::join(connection.bootstrap_servers, ","))},
        {"client.id", client_id},
        {"ssl.ca.location", connection.trusted_certificates_file},
        {"ssl.endpoint.identification.algorithm", "https"},
        {"enable.ssl.certificate.verification", "true"},
        // Together these make librdkafka notice within about half a minute that a broker has stopped answering, although there is
        // nothing to publish (section 13.7).
        {"topic.metadata.refresh.interval.ms", "10000"},
        {"socket.timeout.ms", "10000"},
        // How long a new connection may take, the exchange that starts encryption included. A stalled broker's machine still accepts
        // connections, so librdkafka connects again and waits this long before it says that the broker is down.
        {"socket.connection.setup.timeout.ms", "10000"},
    };
    switch (connection.authentication) {
        case KafkaAuthentication::ScramSha512:
            properties.insert(properties.end(), {{"security.protocol", "SASL_SSL"},
                                                 {"sasl.mechanisms", "SCRAM-SHA-512"},
                                                 {"sasl.username", connection.username},
                                                 {"sasl.password", connection.password}});
            break;
        case KafkaAuthentication::TlsCertificate:
            properties.insert(properties.end(), {{"security.protocol", "SSL"},
                                                 {"ssl.certificate.location", connection.client_certificate_file},
                                                 {"ssl.key.location", connection.client_key_file}});
            break;
        case KafkaAuthentication::Kerberos:
            // librdkafka puts the name and the file into a command for the shell. The configuration loader refuses any that the shell
            // would read as more than a name.
            properties.insert(properties.end(), {{"security.protocol", "SASL_SSL"},
                                                 {"sasl.mechanisms", "GSSAPI"},
                                                 {"sasl.kerberos.service.name", "kafka"},
                                                 {"sasl.kerberos.principal", connection.kerberos_principal},
                                                 {"sasl.kerberos.keytab", connection.kerberos_keytab_file},
                                                 {"sasl.kerberos.min.time.before.relogin", std::to_string(connection.kerberos_renewal_interval.count())}});
            break;
    }
    return properties;
}

} // un-named namespace

KafkaProperties make_producer_properties(const KafkaConnectionConfiguration& connection, const std::string& client_id) {
    KafkaProperties properties = make_connection_properties(connection, client_id);
    properties.insert(properties.end(), {
                                            {"acks", "-1"},
                                            // Without this, an event that is sent again can be stored after later ones.
                                            {"enable.idempotence", "true"},
                                            // The most that idempotence allows.
                                            {"max.in.flight.requests.per.connection", "5"},
                                            {"message.send.max.retries", "2147483647"},
                                            // When Kafka refuses an event for good, nothing after it is stored either.
                                            {"enable.gapless.guarantee", "true"},
                                            // librdkafka never gives up on an event. With any limit here it can drop one and store those after it
                                            // (section 12.2). The program that publishes has a limit of its own.
                                            {"message.timeout.ms", "0"},
                                            {"partitioner", "murmur2"},
                                            {"linger.ms", "1"},
                                            {"queue.buffering.max.messages", std::to_string(ExternalMessagingConfigurationLoader::kafka_unconfirmed_limit)},
                                            {"queue.buffering.max.kbytes", "1048576"},
                                            {"batch.num.messages", "10000"},
                                            // The deploy step requires a topic to accept batches of this size.
                                            {"batch.size", "1000000"},
                                            {"compression.codec", connection.compress_events ? "lz4" : "none"},
                                            {"request.timeout.ms", "30000"},
                                            report_connections_every_second,
                                        });
    return properties;
}

KafkaProperties make_reader_properties(const KafkaConnectionConfiguration& connection, const std::string& client_id) {
    KafkaProperties properties = make_connection_properties(connection, client_id);
    properties.insert(properties.end(), {
                                            {"enable.auto.commit", "false"},
                                            // Reports the end of a topic, which is how a topic that holds no event is recognised.
                                            {"enable.partition.eof", "true"},
                                            // Where to go when every event has been removed, so that the place before the end no longer exists.
                                            {"auto.offset.reset", "latest"},
                                            // Kafka waits this long for a message to arrive before it says that the end has been reached.
                                            {"fetch.wait.max.ms", "10"},
                                        });
    return properties;
}

KafkaProperties make_watching_properties(const KafkaConnectionConfiguration& connection, const std::string& client_id) {
    KafkaProperties properties = make_connection_properties(connection, client_id);
    properties.insert(properties.end(), {{"enable.auto.commit", "false"}, report_connections_every_second});
    return properties;
}

} // namespaces

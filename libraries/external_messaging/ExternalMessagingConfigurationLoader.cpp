// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <external_messaging/ExternalMessagingConfigurationLoader.hpp>

#include <external_messaging/ConfigurationSectionReader.hpp>
#include <external_messaging/ConsumerConfiguration.hpp>
#include <external_messaging/ConsumerStart.hpp>
#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/KafkaAuthentication.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/ProducerConfiguration.hpp>
#include <external_messaging/ProgramTopic.hpp>
#include <external_messaging/RegisteredSchema.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

namespace external_messaging {

namespace {

constexpr std::string_view section_name = "external_messaging";

std::vector<std::string_view> names_of(const std::vector<ExternalMessagingSystem>& systems) {
    std::vector<std::string_view> names;
    names.reserve(systems.size());
    for (const ExternalMessagingSystem system : systems) {
        names.push_back(to_string(system));
    }
    return names;
}

bool contains(const std::vector<std::string>& names, std::string_view name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

// Reads the name of one of `choices`, each of which has a to_string(). Returns whether it was one of them.
template <typename Choice> bool read_choice(ConfigurationSectionReader& reader, std::string_view key, const std::vector<Choice>& choices, Choice& chosen) {
    std::string name;
    if (!reader.read(key, name)) {
        return false;
    }
    std::vector<std::string_view> names;
    for (const Choice choice : choices) {
        if (name == to_string(choice)) {
            chosen = choice;
            return true;
        }
        names.push_back(to_string(choice));
    }
    reader.add_problem(key, fmt::format("'{}' is not one of: {}", name, fmt::join(names, ", ")));
    return false;
}

// Which of the topics the program was built for its configuration has to list.
enum class TopicsListed : uint8_t { Every, AtLeastOne };

// Reads a list of declared topic names, each of which must be one the program was built for.
void read_topics(ConfigurationSectionReader& reader, std::string_view key, const std::vector<ProgramTopic>& built_for, TopicsListed required,
                 std::vector<std::string>& listed) {
    if (!reader.read(key, listed)) {
        return;
    }
    for (size_t index = 0; index < listed.size(); ++index) {
        const std::string& name = listed[index];
        const bool known =
            std::any_of(built_for.begin(), built_for.end(), [&name](const ProgramTopic& program_topic) { return program_topic.topic.name() == name; });
        if (!known) {
            reader.add_problem(key, fmt::format("'{}' is not a topic this program was built to use", name));
        }
        if (std::count(listed.begin(), listed.begin() + static_cast<std::ptrdiff_t>(index), name) == 1) {
            reader.add_problem(key, fmt::format("'{}' is listed more than once", name));
        }
    }
    if (required == TopicsListed::Every) {
        for (const ProgramTopic& program_topic : built_for) {
            if (!contains(listed, program_topic.topic.name())) {
                reader.add_problem(key, fmt::format("'{}' is not listed, and this program publishes to it", program_topic.topic.name()));
            }
        }
    } else if (listed.empty()) {
        reader.add_problem(key, "lists no topic");
    }
}

ProducerConfiguration read_producer(ConfigurationSectionReader& reader, const std::vector<ProgramTopic>& produces) {
    ProducerConfiguration producer;
    reader.read_text("producer_identity", producer.producer_identity);
    read_topics(reader, "producer_topics", produces, TopicsListed::Every, producer.topics);
    reader.read_positive("confirmation_timeout", producer.confirmation_timeout);
    reader.read_positive("retry_delay", producer.retry_delay);
    reader.read_positive("cannot_store_alarm_after", producer.cannot_store_alarm_after);
    const bool high_read = reader.read_positive("unconfirmed_high_watermark", producer.unconfirmed_high_watermark);
    const bool low_read = reader.read_positive("unconfirmed_low_watermark", producer.unconfirmed_low_watermark);
    if (high_read && low_read && producer.unconfirmed_low_watermark >= producer.unconfirmed_high_watermark) {
        reader.add_problem("unconfirmed_low_watermark", fmt::format("{} is not below unconfirmed_high_watermark, which is {}",
                                                                    producer.unconfirmed_low_watermark, producer.unconfirmed_high_watermark));
    }
    return producer;
}

ConsumerConfiguration read_consumer(ConfigurationSectionReader& reader, const std::vector<ProgramTopic>& consumes) {
    ConsumerConfiguration consumer;
    read_topics(reader, "consumer_topics", consumes, TopicsListed::AtLeastOne, consumer.topics);
    reader.read_text("consumer_name", consumer.consumer_name);
    read_choice(reader, "start_when_no_saved_position", {ConsumerStart::Oldest, ConsumerStart::Newest}, consumer.start_when_no_saved_position);
    return consumer;
}

// Whether `address` is "host:port". An IPv6 address is written in square brackets, so the port follows the last colon.
bool is_host_and_port(std::string_view address) {
    const size_t colon = address.rfind(':');
    if (colon == std::string_view::npos || colon == 0) {
        return false;
    }
    const std::string_view host = address.substr(0, colon);
    if (host.find_first_of(" \t,/") != std::string_view::npos || (host.find(':') != std::string_view::npos && (host.front() != '[' || host.back() != ']'))) {
        return false;
    }
    const std::string_view port_text = address.substr(colon + 1);
    int port = 0;
    const auto [end, error] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
    return error == std::errc{} && end == port_text.data() + port_text.size() && port >= 1 && port <= 65'535;
}

void read_schemas(ConfigurationSectionReader& reader, const std::vector<ProgramTopic>& produces, std::vector<RegisteredSchema>& schemas) {
    const size_t count = reader.array_size("schemas");
    for (size_t index = 0; index < count; ++index) {
        ConfigurationSectionReader entry = reader.inner(fmt::format("schemas[{}]", index));
        RegisteredSchema schema;
        entry.read_text("message", schema.message_type);
        entry.read_positive("version", schema.version);
        entry.read_positive("registry_id", schema.registry_id);
        const auto written = std::find_if(produces.begin(), produces.end(),
                                          [&schema](const ProgramTopic& program_topic) { return program_topic.message_type == schema.message_type; });
        if (written == produces.end()) {
            entry.add_problem("message", fmt::format("this program does not write '{}'", schema.message_type));
        } else if (written->schema_version != schema.version) {
            entry.add_problem("version", fmt::format("is {}, but this program writes version {} of {}. The configuration is from another release's deployment",
                                                     schema.version, written->schema_version, schema.message_type));
        }
        const bool repeated =
            std::any_of(schemas.begin(), schemas.end(), [&schema](const RegisteredSchema& earlier) { return earlier.message_type == schema.message_type; });
        if (repeated) {
            entry.add_problem("message", fmt::format("there is more than one entry for '{}'", schema.message_type));
        }
        schemas.push_back(std::move(schema));
    }
    for (const ProgramTopic& program_topic : produces) {
        const bool present = std::any_of(schemas.begin(), schemas.end(),
                                         [&program_topic](const RegisteredSchema& schema) { return schema.message_type == program_topic.message_type; });
        if (!present) {
            reader.add_problem("schemas", fmt::format("there is no entry for '{}', which this program writes", program_topic.message_type));
        }
    }
}

// The ways of logging in to Kafka that this build of the library has.
std::vector<KafkaAuthentication> authentications_built() {
#ifdef EXTERNAL_MESSAGING_HAS_KERBEROS
    return {KafkaAuthentication::ScramSha512, KafkaAuthentication::TlsCertificate, KafkaAuthentication::Kerberos};
#else
    return {KafkaAuthentication::ScramSha512, KafkaAuthentication::TlsCertificate};
#endif
}

// librdkafka runs kinit through the shell, with the principal as it is and the file's name in double quotes, so neither may hold anything that
// the shell would act on.
void read_kerberos(ConfigurationSectionReader& reader, KafkaConnectionConfiguration& kafka) {
    constexpr std::string_view letters_of_a_principal = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-/@";
    constexpr std::chrono::hours longest_renewal_interval{24};
    if (reader.read_text("kerberos_principal", kafka.kerberos_principal) &&
        (kafka.kerberos_principal.front() == '-' || kafka.kerberos_principal.find_first_not_of(letters_of_a_principal) != std::string::npos)) {
        reader.add_problem("kerberos_principal",
                           fmt::format("'{}' may hold only letters, digits and . _ - / @, and may not begin with -", kafka.kerberos_principal));
    }
    reader.read_file_name("kerberos_keytab_file", kafka.kerberos_keytab_file);
    if (kafka.kerberos_keytab_file.find_first_of("\"$`\\\n") != std::string::npos) {
        reader.add_problem("kerberos_keytab_file", fmt::format("'{}' holds a character that has a meaning to the shell", kafka.kerberos_keytab_file));
    }
    reader.read_positive("kerberos_renewal_interval", kafka.kerberos_renewal_interval);
    if (kafka.kerberos_renewal_interval > longest_renewal_interval) {
        reader.add_problem("kerberos_renewal_interval", "must be at most 24 hours");
    }
    const char* tickets = std::getenv("KRB5CCNAME"); // NOLINT(concurrency-mt-unsafe) -- read while the program is starting
    if (tickets == nullptr || *tickets == '\0') {
        reader.add_problem("authentication", "'kerberos' needs the environment variable KRB5CCNAME, which names the file to keep the program's tickets in. "
                                             "Without it, Kerberos keeps them in a file under /tmp that every program of the same user shares");
    }
}

KafkaConnectionConfiguration read_kafka(ConfigurationSectionReader& reader, const std::vector<ProgramTopic>& produces) {
    KafkaConnectionConfiguration kafka;
    if (reader.read("bootstrap_servers", kafka.bootstrap_servers)) {
        if (kafka.bootstrap_servers.empty()) {
            reader.add_problem("bootstrap_servers", "lists no server");
        }
        for (const std::string& server : kafka.bootstrap_servers) {
            if (!is_host_and_port(server)) {
                reader.add_problem("bootstrap_servers", fmt::format("'{}' is not of the form host:port", server));
            }
        }
    }
    reader.read_text("topic_prefix", kafka.topic_prefix);
    reader.read_file_name("trusted_certificates_file", kafka.trusted_certificates_file);
    const bool authentication_read = read_choice(reader, "authentication", authentications_built(), kafka.authentication);
    if (authentication_read && kafka.authentication == KafkaAuthentication::ScramSha512) {
        reader.read_text("username", kafka.username);
        reader.read_password("password_environment_variable", kafka.password);
    } else if (authentication_read && kafka.authentication == KafkaAuthentication::Kerberos) {
        read_kerberos(reader, kafka);
    } else if (authentication_read) {
        reader.read_file_name("client_certificate_file", kafka.client_certificate_file);
        reader.read_file_name("client_key_file", kafka.client_key_file);
    } else {
        for (const std::string_view key : {"username", "password_environment_variable", "client_certificate_file", "client_key_file", "kerberos_principal",
                                           "kerberos_keytab_file", "kerberos_renewal_interval"}) {
            reader.leave_unchecked(key);
        }
    }
    if (produces.empty()) {
        // A program that only consumes sends nothing to compress, and finds each schema's number in the event itself.
        return kafka;
    }
    reader.read("compress_events", kafka.compress_events);

    ConfigurationSectionReader registry = reader.inner("registry");
    if (registry.read_text("url", kafka.registry.url) && kafka.registry.url.rfind("https://", 0) != 0) {
        registry.add_problem("url", fmt::format("'{}' does not begin with https://", kafka.registry.url));
    }
    registry.read_file_name("trusted_certificates_file", kafka.registry.trusted_certificates_file);
    registry.read_text("username", kafka.registry.username);
    registry.read_password("password_environment_variable", kafka.registry.password);
    registry.read_positive("startup_check_timeout", kafka.registry.startup_check_timeout);

    read_schemas(reader, produces, kafka.schemas);
    return kafka;
}

} // un-named namespace

std::vector<ExternalMessagingSystem> ExternalMessagingConfigurationLoader::systems_built() {
#ifdef EXTERNAL_MESSAGING_HAS_KAFKA
    return {ExternalMessagingSystem::Test, ExternalMessagingSystem::Kafka};
#else
    return {ExternalMessagingSystem::Test};
#endif
}

ExternalMessagingConfiguration ExternalMessagingConfigurationLoader::load(const pubsub_itc_fw::TomlConfiguration& toml,
                                                                          const std::vector<ProgramTopic>& produces, const std::vector<ProgramTopic>& consumes,
                                                                          const std::vector<ExternalMessagingSystem>& available) {
    std::vector<std::string> problems;
    ConfigurationSectionReader reader(toml, std::string(section_name), problems);
    ExternalMessagingConfiguration configuration;

    std::string system_name;
    if (!reader.read("system", system_name)) {
        throw pubsub_itc_fw::ConfigurationException(problems.front());
    }
    const auto chosen =
        std::find_if(available.begin(), available.end(), [&system_name](ExternalMessagingSystem system) { return system_name == to_string(system); });
    if (chosen == available.end()) {
        // Nothing else is checked, because which keys belong in the section depends on the system.
        throw pubsub_itc_fw::ConfigurationException(fmt::format("{}: '{}' is not built into this program, which has: {}", reader.full_name("system"),
                                                                system_name, fmt::join(names_of(available), ", ")));
    }
    configuration.system = *chosen;

    if (!produces.empty()) {
        configuration.producer = read_producer(reader, produces);
    }
    if (!consumes.empty()) {
        configuration.consumer = read_consumer(reader, consumes);
    }
    if (configuration.system == ExternalMessagingSystem::Kafka) {
        ConfigurationSectionReader kafka = reader.inner("kafka");
        configuration.kafka = read_kafka(kafka, produces);
        if (configuration.producer.has_value() && configuration.producer->unconfirmed_high_watermark >= kafka_unconfirmed_limit) {
            reader.add_problem("unconfirmed_high_watermark", fmt::format("{} is not below {}, the most unconfirmed events the Kafka client library may hold",
                                                                         configuration.producer->unconfirmed_high_watermark, kafka_unconfirmed_limit));
        }
    }

    const std::string reason = fmt::format("system is {}", system_name);
    for (const std::string_view other : {"kafka", "pulsar"}) {
        if (other != system_name) {
            toml.declare_present_on_purpose(reader.full_name(other), reason);
        }
    }
    for (const std::string& key : toml.unread_keys(section_name)) {
        problems.push_back(fmt::format("{}: unknown key", key));
    }
    if (!problems.empty()) {
        throw pubsub_itc_fw::ConfigurationException(fmt::format("{}", fmt::join(problems, "\n")));
    }
    return configuration;
}

} // namespaces
